/*
 * Sector-direct reads of the game's DAT files: which files qualify, and how a
 * read into guest memory is cut into whole-sector reads through a host buffer.
 *
 * Reading DATs through libfat goes a cluster per command and manages only
 * 1.5-3.4 MB/s, while straight card reads run at 9.6 MB/s. So a DAT opened
 * read only uses xiwl's fixed read-only handle (its clusters mapped at open),
 * and each read takes whole sectors from the card into a host buffer of
 * FFXI_WII_DATBOUNCE_KB (256 by default), then copies them into guest memory.
 *
 * Why not read straight into guest pages: IOS writes physical memory and takes
 * no fault, but a guest page is mapped by the pager on a fault (mmu_wii.h).
 * Every page of the span would have to be resident and pinned, one command a
 * page, for the whole transfer. Copying from the buffer takes the page faults
 * outside the card's lock, so a fault that needs the card never waits behind
 * this transfer.
 *
 * No I/O here: tests/wii_datfree_test.c runs it on the host.
 */
#pragma once

#include <stdint.h>
#include <string.h>

/* Whether a path ends in ".dat", in any case. */
static inline int dat_is_dat(const char *path)
{
	size_t n = path ? strlen(path) : 0u;

	if (n < 5)
		return 0;
	const char *x = path + n - 4;
	return x[0] == '.' && (x[1] | 0x20) == 'd' && (x[2] | 0x20) == 'a' &&
	       (x[3] | 0x20) == 't';
}

/*
 * Whether a read-only open of path may go sector-direct: on the SD card
 * ("sd:/"), ending in ".dat", and not in a "user" folder (any case). FFXI
 * writes to its USER folders, and a read-only handle's map, made at open,
 * would not follow those writes. DATs opened for writing are refused too
 * (struct DatWritten).
 */
static inline int dat_direct_path_ok(const char *path)
{
	if (!path || strncmp(path, "sd:/", 4) != 0)
		return 0;
	if (strlen(path) < 8 || !dat_is_dat(path))
		return 0;
	for (const char *p = path; (p = strchr(p, '/')) != NULL; ++p)
		if ((p[1] | 0x20) == 'u' && (p[2] | 0x20) == 's' &&
		    (p[3] | 0x20) == 'e' && (p[4] | 0x20) == 'r' && p[5] == '/')
			return 0;
	return 1;
}

/*
 * DATs this run opened for writing, recorded by plat_posix.c at open under its
 * lock. Each is a hash of the path, case folded (FAT names have no case) with
 * '\\' as '/'. Such a file is never opened sector-direct, and a sector-direct
 * handle opened earlier falls back to libfat, since its map would not follow
 * the writer's clusters. Past DAT_WRITTEN_MAX, every DAT counts as written.
 */
#define DAT_WRITTEN_MAX 64u
struct DatWritten {
	uint32_t hash[DAT_WRITTEN_MAX];
	uint32_t n;
	int full;
};

static inline uint32_t dat_path_hash(const char *path)
{
	uint32_t h = 2166136261u;

	for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
		unsigned int c = *p == '\\'		  ? '/' :
				 (*p >= 'A' && *p <= 'Z') ? *p | 0x20u :
							    *p;
		h = (h ^ c) * 16777619u;
	}
	return h;
}

static inline void dat_written_add(struct DatWritten *w, uint32_t hash)
{
	for (uint32_t i = 0; i < w->n; ++i)
		if (w->hash[i] == hash)
			return;
	if (w->n < DAT_WRITTEN_MAX)
		w->hash[w->n++] = hash;
	else
		w->full = 1;
}

static inline int dat_written_has(const struct DatWritten *w, uint32_t hash)
{
	if (w->full)
		return 1;
	for (uint32_t i = 0; i < w->n; ++i)
		if (w->hash[i] == hash)
			return 1;
	return 0;
}

/*
 * One step of a read of `left` bytes at file offset `pos` through a buffer of
 * `bounce` bytes (a multiple of 512, at least 1024). Read `span` bytes of
 * whole sectors at `at`, then copy out `take` bytes starting `skip` bytes in
 * (skip < 512, take > 0). The span stops at the read's last sector, which lies
 * within the file's size rounded up to a sector, as xiwl's
 * wl_platform_fs_read_sectors allows.
 */
struct DatChunk {
	uint64_t at;
	uint32_t span, skip, take;
};

static inline struct DatChunk dat_chunk(uint64_t pos, uint32_t left,
					uint32_t bounce)
{
	struct DatChunk c;

	c.at = pos & ~(uint64_t)511u;
	c.skip = (uint32_t)(pos - c.at);
	uint64_t end = (pos + left + 511u) & ~(uint64_t)511u;
	uint64_t room = end - c.at;

	c.span = room < bounce ? (uint32_t)room : bounce;
	uint32_t avail = c.span - c.skip;

	c.take = avail < left ? avail : left;
	return c;
}
