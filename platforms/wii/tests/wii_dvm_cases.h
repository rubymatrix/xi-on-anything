/*
 * Cases for libdvm's disc cache (dvmDiscCacheCreate, fixed in
 * dvm_cache_fix.c) over a disc in memory. Each case replays a transfer that
 * libdvm 2.1.0's cache gets wrong every time. Run by the pager test
 * (wii_pager_test.c, phase "dvm") and on the host by wii_dvm_cache_test.c
 * (tools/build_wii.py dvm-test): against the fix, with the fix undone, and
 * under qemu-ppc against libfat.a's own object, where every case must fail.
 *
 * The bug (dvm_cache_fix.c explains it): a transfer that misses on a part page
 * and runs into the next page, which is cached, treats that page as not
 * cached. It reloads it into a second entry (part page) or goes around it to
 * the card (whole pages). FatFs sends at most a cluster per call, so on a
 * card whose 8 KB clusters are not aligned to libdvm's 64-sector pages, every
 * fourth cluster is such a transfer.
 *
 * The includer provides DvmDisc, DvmDiscIface, sec_t and dvmDiscCacheCreate
 * (dvm.h or stand-ins), DC_ALLOC_ALIGNED(bytes) for a 32-byte aligned block
 * that free() takes, and DC_CHECK(ok, fmt, ...). dc_run() returns a mask of
 * the failed cases (bit i: case i + 1).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DC_SECTORS 3072u /* a 1.5 MB disc */
/* A transfer's buffer: 128 KB, four groups of the kept swap file. */
#define DC_BUF_SECTORS 256u
#define DC_CASES 8u

struct DcDisc {
	DvmDisc base;
	uint8_t *data;
};

static struct DcDisc g_dc_disc;
/* The model: the generation each sector should read. */
static uint32_t *g_dc_gen;
/* 32-byte aligned, since whole pages may go straight to the disc. */
static uint8_t *g_dc_buf;
static uint32_t g_dc_next_gen, g_dc_first_bad;

static bool dc_disc_read(DvmDisc *d, void *b, sec_t s, sec_t n)
{
	struct DcDisc *m = (struct DcDisc *)d;

	if (s >= DC_SECTORS || n > DC_SECTORS - s)
		return false;
	memcpy(b, m->data + (size_t)s * 512u, (size_t)n * 512u);
	return true;
}

static bool dc_disc_write(DvmDisc *d, const void *b, sec_t s, sec_t n)
{
	struct DcDisc *m = (struct DcDisc *)d;

	if (s >= DC_SECTORS || n > DC_SECTORS - s)
		return false;
	memcpy(m->data + (size_t)s * 512u, b, (size_t)n * 512u);
	return true;
}

static void dc_disc_flush(DvmDisc *d)
{
	(void)d;
}
/* The cache's destroy only drops its user. The disc stays. */
static void dc_disc_destroy(DvmDisc *d)
{
	(void)d;
}
static const DvmDiscIface g_dc_disc_vt = { dc_disc_destroy, dc_disc_read,
					   dc_disc_write, dc_disc_flush };

/* A sector's words: its number, its generation, then a mix of both. */
static inline uint32_t dc_word(uint32_t sector, uint32_t gen, uint32_t k)
{
	return k == 0 ? sector :
	       k == 1 ? gen :
			(sector * 0x9E3779B1u) ^ (gen * 0x85EBCA77u) ^
				(k * 0xC2B2AE3Du);
}

static void dc_fill(uint8_t *p, uint32_t sector, uint32_t gen)
{
	uint32_t *w = (uint32_t *)p;

	for (uint32_t k = 0; k < 128u; ++k)
		w[k] = dc_word(sector, gen, k);
}

static int dc_same(const uint8_t *p, uint32_t sector, uint32_t gen)
{
	const uint32_t *w = (const uint32_t *)p;

	for (uint32_t k = 0; k < 128u; ++k)
		if (w[k] != dc_word(sector, gen, k))
			return 0;
	return 1;
}

/*
 * Resets the disc to generation 0 and opens a cache of `pages` pages of 64
 * sectors over it.
 */
static DvmDisc *dc_open(uint32_t pages)
{
	for (uint32_t s = 0; s < DC_SECTORS; ++s) {
		dc_fill(g_dc_disc.data + (size_t)s * 512u, s, 0);
		g_dc_gen[s] = 0;
	}
	g_dc_disc.base.vt = &g_dc_disc_vt;
	/* "DCMD": not one of libdvm's drivers. */
	g_dc_disc.base.io_type = 0x44434D44u;
	g_dc_disc.base.features = 3u;
	g_dc_disc.base.num_users = 0;
	g_dc_disc.base.sector_shift = 9;
	g_dc_disc.base.num_sectors = DC_SECTORS;
	g_dc_next_gen = 1;
	g_dc_first_bad = ~0u;
	DvmDisc *c = dvmDiscCacheCreate(&g_dc_disc.base, pages, 64);
	return c == &g_dc_disc.base ? NULL : c;
}

/*
 * One cache call: a write of a fresh generation (the model follows), or a read
 * checked against the model. Returns the number of sectors that read wrong.
 */
static uint32_t dc_io(DvmDisc *c, uint32_t s, uint32_t n, int write)
{
	if (!n || n > DC_BUF_SECTORS)
		return 0;
	if (write) {
		uint32_t gen = g_dc_next_gen++;

		for (uint32_t i = 0; i < n; ++i) {
			dc_fill(g_dc_buf + i * 512u, s + i, gen);
			g_dc_gen[s + i] = gen;
		}
		return c->vt->write_sectors(c, g_dc_buf, s, n) ? 0 : n;
	}
	memset(g_dc_buf, 0, (size_t)n * 512u);
	if (!c->vt->read_sectors(c, g_dc_buf, s, n))
		return n;
	uint32_t bad = 0;

	for (uint32_t i = 0; i < n; ++i)
		if (!dc_same(g_dc_buf + i * 512u, s + i, g_dc_gen[s + i])) {
			if (!bad && g_dc_first_bad == ~0u)
				g_dc_first_bad = s + i;
			++bad;
		}
	return bad;
}

/*
 * Flushes and closes the cache. Returns the number of disc sectors that do not
 * hold their last write.
 */
static uint32_t dc_close(DvmDisc *c)
{
	c->vt->flush(c);
	c->vt->destroy(c);
	uint32_t bad = 0;

	for (uint32_t s = 0; s < DC_SECTORS; ++s)
		if (!dc_same(g_dc_disc.data + (size_t)s * 512u, s, g_dc_gen[s]))
			++bad;
	return bad;
}

/*
 * A contiguous file on a FAT card, moved as FatFs does: `cs`-sector clusters
 * from data sector `data0`, the file from cluster `c0`. A transfer is split at
 * clusters, one call each. dc_file_io takes the file's sector fs and returns
 * the number of sectors that read wrong.
 */
struct DcFile {
	uint32_t data0, cs, c0;
};

static uint32_t dc_file_io(DvmDisc *c, const struct DcFile *f, uint32_t fs,
			   uint32_t n, int write)
{
	uint32_t bad = 0;

	while (n) {
		uint32_t in = fs % f->cs;
		uint32_t m = f->cs - in < n ? f->cs - in : n;

		bad += dc_io(c, f->data0 + (f->c0 + fs / f->cs) * f->cs + in, m,
			     write);
		fs += m;
		n -= m;
	}
	return bad;
}

/*
 * One-sector reads of `count` pages from `page` on. Stands for other traffic
 * (the FAT, folders) that ages the cache's pages.
 */
static void dc_touch(DvmDisc *c, uint32_t page, uint32_t count)
{
	for (uint32_t i = 0; i < count; ++i)
		dc_io(c, (page + i) * 64u + 1u, 1, 0);
}

static uint32_t dc_rng;
static uint32_t dc_rnd(void)
{
	dc_rng ^= dc_rng << 13;
	dc_rng ^= dc_rng >> 17;
	dc_rng ^= dc_rng << 5;
	return dc_rng;
}

/*
 * Random traffic of the kept swap file on a card laid out as `f`, over
 * `groups` groups of 8 slots of 4 KB (64 sectors):
 *   - batches: 1-4 whole groups written at once,
 *   - single slots written alone,
 *   - faults: one or two groups read from a group's start,
 *   - reads of 1-16 slots from any slot,
 *   - other traffic: 1-8 sector transfers before the data area.
 * Returns the stale sectors read and adds the disc's wrong sectors after a
 * flush to *lost.
 */
static uint32_t dc_kept_traffic(DvmDisc *c, const struct DcFile *f,
				uint32_t groups, uint32_t ops, uint32_t seed,
				uint32_t *lost)
{
	uint32_t bad = 0;

	dc_rng = seed;
	for (uint32_t op = 0; op < ops; ++op) {
		uint32_t r = dc_rnd() % 16u;
		uint32_t g = dc_rnd() % groups;

		if (r < 4) {
			/* A batch. */
			uint32_t n = 1u + dc_rnd() % 4u;

			if (g + n > groups)
				g = groups - n;
			bad += dc_file_io(c, f, g * 64u, n * 64u, 1);
		} else if (r < 6) {
			/* A single slot. */
			bad += dc_file_io(c, f, (g * 8u + dc_rnd() % 8u) * 8u,
					  8u, 1);
		} else if (r < 9) {
			/* A fault: its group, and maybe the next. */
			uint32_t n = g + 1u < groups && (dc_rnd() & 1u) ? 2u :
									  1u;

			bad += dc_file_io(c, f, g * 64u, n * 64u, 0);
		} else if (r < 11) {
			/* A read from any slot. */
			uint32_t s = g * 8u + dc_rnd() % 8u;
			uint32_t n = 1u + dc_rnd() % 16u;

			if (s + n > groups * 8u)
				n = groups * 8u - s;
			bad += dc_file_io(c, f, s * 8u, n * 8u, 0);
		} else {
			/* The rest of the card's traffic. */
			uint32_t s = dc_rnd() % (f->data0 - 8u);
			uint32_t n = 1u + dc_rnd() % 8u;

			bad += dc_io(c, s, n, r < 13);
		}
	}
	*lost += dc_close(c);
	return bad;
}

static uint32_t dc_run(void)
{
	uint32_t failed = 0, lost = 0, bad = 0;

	g_dc_disc.data = (uint8_t *)malloc((size_t)DC_SECTORS * 512u);
	g_dc_gen = (uint32_t *)malloc(DC_SECTORS * sizeof(*g_dc_gen));
	g_dc_buf = (uint8_t *)DC_ALLOC_ALIGNED(DC_BUF_SECTORS * 512u);
	if (!g_dc_disc.data || !g_dc_gen || !g_dc_buf) {
		DC_CHECK(0, "dvm: memory for the disc in memory (%u KB)",
			 (unsigned int)(DC_SECTORS / 2u));
		free(g_dc_disc.data);
		free(g_dc_gen);
		free(g_dc_buf);
		return (1u << DC_CASES) - 1u;
	}
	DvmDisc *c;
#define DC_CASE(i, ok, fmt, ...)                                               \
	do {                                                                   \
		int ok_ = (ok);                                                \
		DC_CHECK(ok_, "dvm %u: " fmt, (unsigned int)(i), __VA_ARGS__); \
		if (!ok_)                                                      \
			failed |= 1u << ((i) - 1u);                            \
	} while (0)

	/*
	 * 1. A read from an uncached page into the next page, which is cached
	 * and changed. 4 pages, libdvm's default. Write 64..71, read 56..71 in
	 * one call, then 64..71.
	 */
	c = dc_open(4);
	if (c) {
		dc_io(c, 64, 8, 1);
		bad = dc_io(c, 56, 16, 0);
		bad += dc_io(c, 64, 8, 0);
		lost = dc_close(c);
		DC_CASE(1, bad == 0 && lost == 0,
			"a read of 56..71 (64..71 cached, changed) reads the change: %u sectors stale, %u wrong on the disc after a flush",
			(unsigned int)bad, (unsigned int)lost);
	}
	/*
	 * 2. The same as a write: write 64..79, then 56..71 in one call, read
	 * back and flush. libdvm 2.1.0 puts the second write in a copy, and the
	 * first entry's write-back then puts the older 64..71 on the disc.
	 */
	c = dc_open(4);
	if (c) {
		dc_io(c, 64, 16, 1);
		dc_io(c, 56, 16, 1);
		bad = dc_io(c, 56, 24, 0);
		lost = dc_close(c);
		DC_CASE(2, bad == 0 && lost == 0,
			"a write of 56..71 over 64..79 (cached, changed) is kept: %u sectors stale, %u wrong on the disc after a flush (a lost write)",
			(unsigned int)bad, (unsigned int)lost);
	}
	/*
	 * 3. Whole aligned pages, which go straight to the disc, past a cached
	 * page. Write 130..131 (page 128 cached, changed), then read 40..199 in
	 * one call: 40..63 (a miss), whole pages 64 and 128, then part of 192.
	 */
	c = dc_open(4);
	if (c) {
		dc_io(c, 130, 2, 1);
		bad = dc_io(c, 40, 160, 0);
		lost = dc_close(c);
		DC_CASE(3, bad == 0 && lost == 0,
			"an aligned read of 40..199 past page 128 (cached, changed) reads its change: %u sectors stale, %u wrong on the disc",
			(unsigned int)bad, (unsigned int)lost);
	}
	/*
	 * 4. The same as a write: write 40..199 in one call over 130..131
	 * (cached, changed), read 128..135 and flush. libdvm 2.1.0 writes the
	 * new 128..191 around the cached page, whose write-back then puts the
	 * older 130..131 over them.
	 */
	c = dc_open(4);
	if (c) {
		dc_io(c, 130, 2, 1);
		dc_io(c, 40, 160, 1);
		bad = dc_io(c, 128, 8, 0);
		lost = dc_close(c);
		DC_CASE(4, bad == 0 && lost == 0,
			"an aligned write of 40..199 past page 128 (cached, changed) is kept: %u sectors stale, %u wrong on the disc",
			(unsigned int)bad, (unsigned int)lost);
	}
	/*
	 * 5. Bug B, seen as a swap page read back as zeros while the card held
	 * its bytes. The kept swap file on a card with 8 KB clusters from
	 * sector 1032 (8 past a page) and the file from cluster 3, so its 32 KB
	 * groups start at sector 56 of a page. 16 pages, as xiwl mounts it.
	 * Write group 4 (pages Q and Q+1 changed), other traffic, group 5 (Q+1
	 * again, and Q+2), more traffic (Q evicted, Q+1 kept), then a fault
	 * reads groups 4 and 5. Its first cluster straddles Q and Q+1, and
	 * libdvm 2.1.0 reloads Q+1 from the card, so slots 1-7 of group 4 read
	 * old bytes.
	 */
	c = dc_open(16);
	if (c) {
		const struct DcFile kept = { 1032u, 16u, 3u };

		dc_file_io(c, &kept, 4u * 64u, 64u, 1);
		dc_touch(c, 0, 13);
		dc_file_io(c, &kept, 5u * 64u, 64u, 1);
		dc_touch(c, 13, 2);
		bad = dc_file_io(c, &kept, 4u * 64u, 128u, 0);
		/* And the next fault: the stale copy stays first. */
		bad += dc_file_io(c, &kept, 4u * 64u, 64u, 0);
		lost = dc_close(c);
		DC_CASE(5, bad == 0 && lost == 0,
			"the kept swap file's group read (data at 1032, groups at a page's 56) reads the batch written: %u sectors stale (first %d), %u wrong on the disc",
			(unsigned int)bad,
			g_dc_first_bad == ~0u ? -1 : (int)g_dc_first_bad,
			(unsigned int)lost);
	}
	/*
	 * 6. Bug A, on the plat-test's card: 8 KB clusters from sector 545 (33
	 * past a page), as the pager test's file reader and the old swap file
	 * use it. Its cluster at 561..576 has 15 sectors in page 512 and 1 in
	 * page 576, and the slot at 569..576 has 7 and 1. Write a 4-cluster
	 * file, other traffic, the third cluster again (page 576 changed
	 * again), more traffic (512 evicted, 576 kept), then read the
	 * straddling cluster whole, or on a fresh disc the straddling slot
	 * alone. libdvm 2.1.0 reads sector 576 from the card.
	 */
	{
		/* The file's sector, and the sector count. */
		static const uint32_t reads[2][2] = { { 16u, 16u },
						      { 24u, 8u } };
		const struct DcFile rf = { 545u, 16u, 0u };
		uint32_t first = ~0u;

		bad = 0;
		lost = 0;
		for (uint32_t k = 0; k < 2u; ++k) {
			c = dc_open(16);
			if (!c)
				break;
			dc_file_io(c, &rf, 0, 64u, 1);
			dc_touch(c, 32, 13);
			dc_file_io(c, &rf, 32u, 16u, 1);
			dc_touch(c, 45, 2);
			bad += dc_file_io(c, &rf, reads[k][0], reads[k][1], 0);
			if (first == ~0u)
				first = g_dc_first_bad;
			lost += dc_close(c);
		}
		DC_CASE(6, c && bad == 0 && lost == 0,
			"a file's straddling cluster and slot read back (data at 545: the plat-test's card) read their last writes: %u sectors stale (first %d), %u wrong on the disc",
			(unsigned int)bad, first == ~0u ? -1 : (int)first,
			(unsigned int)lost);
	}
	/*
	 * 7, 8. The kept swap file's random traffic on both cards. The seed is
	 * fixed, so each run makes the same transfers.
	 */
	{
		static const struct DcFile cards[2] = { { 1032u, 16u, 3u },
							{ 545u, 16u, 0u } };
		for (uint32_t k = 0; k < 2u; ++k) {
			lost = 0;
			bad = 0;
			c = dc_open(16);
			if (c)
				bad = dc_kept_traffic(c, &cards[k], 24u, 3000u,
						      0x5EED0001u + k, &lost);
			DC_CASE(7 + k, c && bad == 0 && lost == 0,
				"the kept swap file's traffic (3000 transfers, data at %u, the file from cluster %u) reads every write: %u sectors stale (first %d), %u wrong on the disc after a flush",
				(unsigned int)cards[k].data0,
				(unsigned int)cards[k].c0, (unsigned int)bad,
				g_dc_first_bad == ~0u ? -1 :
							(int)g_dc_first_bad,
				(unsigned int)lost);
		}
	}
#undef DC_CASE
	free(g_dc_disc.data);
	free(g_dc_gen);
	free(g_dc_buf);
	g_dc_disc.data = NULL;
	g_dc_gen = NULL;
	g_dc_buf = NULL;
	return failed;
}
