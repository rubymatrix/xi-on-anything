/* SPDX-License-Identifier: ZPL-2.1 */
/* SPDX-FileCopyrightText: Copyright fincs, devkitPro */
/*
 * libdvm's disc cache (devkitPro libdvm v2.1.0, source/dvm_cache.c, the
 * dvm_cache.o in libogc 3.1.0's libfat.a) with one fix, marked "xi:". This
 * definition of dvmDiscCacheCreate is linked first, so libfat.a's
 * dvm_cache.o (whose only global it is) is never pulled in. libfat's own
 * mount, app_wii.c's counting disc and xiwl's mount all get this cache. The
 * licence's text, conditions and disclaimer are in
 * wii/xiwl/wl/platform/wii/LICENSE.libdvm.
 *
 * The bug: _dvmDiscCacheReadWrite splits a transfer into one piece per page.
 * Its search returns the page's entry, or else the cached page nearest above
 * it (p), and sets search_base past p so those pages are not searched again.
 * A piece that misses on a partial page reuses an entry for it into the same
 * p, but leaves search_base. The next piece, on the cached page above, is
 * then not searched and is taken as not cached:
 *
 * - A partial page is loaded from the card a second time into another entry.
 *   Reads see the card's older sectors, and a write goes to the copy, which
 *   the first entry's later write-back undoes.
 * - A whole aligned page goes to the card directly, for a length of
 *   p->base_sector - first_sector, which wraps because p is below. The rest
 *   of the transfer skips every cached page.
 *
 * FatFs sends at most a cluster a call. With 8 KB clusters and a data area
 * not aligned to a 64-sector page, every fourth cluster straddles two pages,
 * so the trigger is ordinary. It corrupted the swap file. The cases are in
 * tests/wii_dvm_cases.h (build_wii.py dvm-test).
 *
 * DVM_CACHE_UPSTREAM_BUG (host test only) builds libdvm 2.1.0's logic
 * exactly, without the fix. DVM_CACHE_NO_HEADERS (host test only) means the
 * includer supplies dvm.h's types and the lock functions.
 */
#include <stdalign.h>
#include <stdlib.h>
#include <string.h>
#if !defined(DVM_CACHE_NO_HEADERS)
#include <sys/lock.h>
#include <dvm.h>
#endif

#ifndef LIBDVM_BUFFER_ALIGN
/* (libdvm's CMakeLists.txt, every platform but the GBA) */
#define LIBDVM_BUFFER_ALIGN 32
#endif
#define dvmDebug(...) ((void)0)

#define LIBDVM_EMPTY_PAGE (~(sec_t)0)

#define _dvmCacheCopy memcpy

/* Default implementation */
static bool _dvmIsAlignedAccess(const void *ptr, bool is_write)
{
	(void)is_write;
	uintptr_t addr = (uintptr_t)ptr;

	return (addr & (LIBDVM_BUFFER_ALIGN - 1)) == 0;
}

struct DvmDiscCacheNode;
struct DvmDiscCacheEntry;
struct DvmDiscCache;

struct DvmDiscCacheNode {
	struct DvmDiscCacheEntry *next;
	struct DvmDiscCacheEntry *prev;
};

struct DvmDiscCacheEntry {
	struct DvmDiscCacheNode link;
	sec_t base_sector;
	uint16_t dirty_start;
	uint16_t dirty_end;
};

struct DvmDiscCache {
	DvmDisc base;

	_LOCK_T lock;
	DvmDisc *inner;
	uint8_t *data;
	uint8_t page_shift;
	struct DvmDiscCacheNode list;

	struct DvmDiscCacheEntry entries[];
};

static struct DvmDiscCacheEntry *_dvmDiscCacheSearch(struct DvmDiscCache *self,
						     sec_t page_sector)
{
	sec_t min_sec = LIBDVM_EMPTY_PAGE;
	struct DvmDiscCacheEntry *ret = NULL;

	for (struct DvmDiscCacheEntry *p = self->list.next; p;
	     p = p->link.next) {
		/* Early exit if we find an unallocated cache entry */
		if (p->base_sector == LIBDVM_EMPTY_PAGE)
			break;

		/* Early success on cache hit */
		if (p->base_sector == page_sector)
			return p;

		/* Otherwise: retrieve the nearest subsequent cache entry */
		if (p->base_sector > page_sector && p->base_sector < min_sec) {
			min_sec = p->base_sector;
			ret = p;
		}
	}

	return ret;
}

static uint8_t *_dvmDiscCacheEntryGetData(struct DvmDiscCache *self,
					  struct DvmDiscCacheEntry *p)
{
	return self->data + ((p - self->entries)
			     << (self->page_shift + self->base.sector_shift));
}

static bool _dvmDiscCacheEntryFlush(struct DvmDiscCache *self,
				    struct DvmDiscCacheEntry *p)
{
	/* Do nothing if this entry is already clean */
	if (p->dirty_start >= p->dirty_end)
		return true;

	uint8_t *data = _dvmDiscCacheEntryGetData(self, p) +
			(p->dirty_start << self->base.sector_shift);
	sec_t sector = p->base_sector + p->dirty_start;
	unsigned int sz = p->dirty_end - p->dirty_start;

	dvmDebug(" flush %lx (%u) <- %p\n", sector, sz, data);

	bool ret = dvmDiscWriteSectors(self->inner, data, sector, sz);

	if (ret) {
		/* Mark this entry as clean */
		p->dirty_start = 1U << self->page_shift;
		p->dirty_end = 0;
	} else {
		dvmDebug(" flush error!\n");
	}

	return ret;
}

static void _dvmDiscCacheFlush(DvmDisc *self_)
{
	struct DvmDiscCache *self = (struct DvmDiscCache *)self_;

	__lock_acquire(self->lock);
	dvmDebug("cacheFlush()\n");

	for (struct DvmDiscCacheEntry *p = self->list.next; p;
	     p = p->link.next) {
		/* Early exit if we find an unallocated cache entry */
		if (p->base_sector == LIBDVM_EMPTY_PAGE)
			break;

		_dvmDiscCacheEntryFlush(self, p);
	}

	__lock_release(self->lock);
}

static void _dvmDiscCacheDestroy(DvmDisc *self_)
{
	struct DvmDiscCache *self = (struct DvmDiscCache *)self_;

	_dvmDiscCacheFlush(self_);
	dvmDiscRemoveUser(self->inner);
	__lock_close(self->lock);
	free(self->data);
	free(self);
}

static bool _dvmDiscCacheReadWrite(struct DvmDiscCache *self, uint8_t *buffer,
				   sec_t first_sector, sec_t num_sectors,
				   bool is_write)
{
	/* Early fail on first sector being out of bounds */
	if (first_sector >= self->base.num_sectors)
		return false;

	/* Early fail on last sector being out of bounds */
	sec_t max_sectors = self->base.num_sectors - first_sector;

	if (num_sectors > max_sectors)
		return false;

	const bool is_aligned = _dvmIsAlignedAccess(buffer, is_write);
	const unsigned int sector_shift = self->base.sector_shift;
	const unsigned int page_sz = 1U << self->page_shift;
	const unsigned int page_mask = page_sz - 1;

	struct DvmDiscCacheEntry *p = NULL;
	sec_t search_base = 0;

	while (num_sectors) {
		/* Calculate associated page & offset within page */
		sec_t cur_page_sector = first_sector & ~page_mask;
		unsigned int cur_page_offset = first_sector & page_mask;

		/* Calculate max sectors to access within this page */
		sec_t max_cur_sectors = page_sz - cur_page_offset;
		sec_t cur_sectors = num_sectors < max_cur_sectors ?
					    num_sectors :
					    max_cur_sectors;

		/* Check if the entire page is accessed (not a partial one) */
		bool is_whole = cur_page_offset == 0 && cur_sectors == page_sz;

		/* Search the cache for this page if needed */
		if (cur_page_sector >= search_base) {
			p = _dvmDiscCacheSearch(self, cur_page_sector);
			if (p) {
				dvmDebug(" search %lx -> %p %lx\n",
					 cur_page_sector, p, p->base_sector);
				search_base = p->base_sector + 1;
			} else {
				dvmDebug(" miss %lx\n", cur_page_sector);
				search_base = LIBDVM_EMPTY_PAGE;
			}
		}

		/* Cache hit: */
		if (p && p->base_sector == cur_page_sector) {
_cacheHit:;
			uint8_t *data = _dvmDiscCacheEntryGetData(self, p) +
					(cur_page_offset << sector_shift);
			if (is_write) {
				_dvmCacheCopy(data, buffer,
					      cur_sectors << sector_shift);

				/* Update dirty range */
				unsigned int dirty_end =
					cur_page_offset + cur_sectors;
				if (cur_page_offset < p->dirty_start)
					p->dirty_start = cur_page_offset;
				if (dirty_end > p->dirty_end)
					p->dirty_end = dirty_end;
			} else {
				_dvmCacheCopy(buffer, data,
					      cur_sectors << sector_shift);
			}

			if (!is_whole && p != self->list.next) {
				/* Make this the MRU */
				p->link.prev->link.next = p->link.next;
				(p->link.next ? &p->link.next->link :
						&self->list)
					->prev = p->link.prev;
				p->link.next = self->list.next;
				p->link.next->link.prev = p;
				p->link.prev = NULL;
				self->list.next = p;
			}
		}

		/* Partial access or misaligned access: */
		else if (!is_whole || !is_aligned) {
			p = self->list.prev;
			while (p->base_sector == LIBDVM_EMPTY_PAGE &&
			       p->link.prev &&
			       p->link.prev->base_sector == LIBDVM_EMPTY_PAGE)
				p = p->link.prev;

			if (!_dvmDiscCacheEntryFlush(self, p))
				return false;

			p->base_sector = cur_page_sector;
#if !defined(DVM_CACHE_UPSTREAM_BUG)
			/*
			 * xi: p is no longer the next cached page the last
			 * search found, so search the next page again.
			 */
			search_base = cur_page_sector + 1;
#endif

			if (!is_write || !is_whole) {
				/* Read in... */
				void *data = _dvmDiscCacheEntryGetData(self, p);
				sec_t max_sz = self->inner->num_sectors -
					       cur_page_sector;
				unsigned int sz = page_sz < max_sz ? page_sz :
								     max_sz;
				dvmDebug(" load %lx (%u) -> %p\n",
					 cur_page_sector, sz, data);

				if (!dvmDiscReadSectors(self->inner, data,
							cur_page_sector, sz)) {
					p->base_sector = LIBDVM_EMPTY_PAGE;
					dvmDebug(" load error!\n");
					return false;
				}
			}

			goto _cacheHit;
		}

		/* Direct access (straight into user buffer): */
		else {
			/*
			 * Calculate maximum sectors that can be directly
			 * accessed (up until the next cached page, or the disc
			 * end if no more pages)
			 */
			max_cur_sectors =
				(p ? p->base_sector : self->base.num_sectors) -
				first_sector;
			cur_sectors = num_sectors < max_cur_sectors ?
					      num_sectors :
					      max_cur_sectors;
			dvmDebug(" direct %lx (%lu) %s %p\n", first_sector,
				 cur_sectors, is_write ? "<-" : "->", buffer);

			bool ret;

			if (is_write) {
				ret = dvmDiscWriteSectors(self->inner, buffer,
							  first_sector,
							  cur_sectors);
			} else {
				ret = dvmDiscReadSectors(self->inner, buffer,
							 first_sector,
							 cur_sectors);
			}

			if (!ret) {
				dvmDebug(" direct fail\n");
				return false;
			}
		}

		/* dvmDebug("advance %lx %lx\n", first_sector, cur_sectors); */
		buffer += cur_sectors << self->base.sector_shift;
		first_sector += cur_sectors;
		num_sectors -= cur_sectors;
	}

	return true;
}

static bool _dvmDiscCacheReadSectors(DvmDisc *self_, void *buffer,
				     sec_t first_sector, sec_t num_sectors)
{
	struct DvmDiscCache *self = (struct DvmDiscCache *)self_;

	__lock_acquire(self->lock);
	dvmDebug("cacheRead(%p,0x%lx,%lu)\n", buffer, first_sector,
		 num_sectors);
	bool ret = _dvmDiscCacheReadWrite(self, (uint8_t *)buffer, first_sector,
					  num_sectors, false);
	__lock_release(self->lock);
	return ret;
}

static bool _dvmDiscCacheWriteSectors(DvmDisc *self_, const void *buffer,
				      sec_t first_sector, sec_t num_sectors)
{
	struct DvmDiscCache *self = (struct DvmDiscCache *)self_;

	__lock_acquire(self->lock);
	dvmDebug("cacheWrite(%p,0x%lx,%lu)\n", buffer, first_sector,
		 num_sectors);
	bool ret = _dvmDiscCacheReadWrite(self, (uint8_t *)buffer, first_sector,
					  num_sectors, true);
	__lock_release(self->lock);
	return ret;
}

static const DvmDiscIface s_dvmDiscCacheIface = {
	.destroy = _dvmDiscCacheDestroy,
	.read_sectors = _dvmDiscCacheReadSectors,
	.write_sectors = _dvmDiscCacheWriteSectors,
	.flush = _dvmDiscCacheFlush,
};

DvmDisc *dvmDiscCacheCreate(DvmDisc *inner_disc, unsigned int cache_pages,
			    unsigned int sectors_per_page)
{
	/* Parameter validation */
	if (!cache_pages || !sectors_per_page ||
	    (sectors_per_page & (sectors_per_page - 1)))
		return inner_disc;

	struct DvmDiscCache *disc = (struct DvmDiscCache *)malloc(
		sizeof(struct DvmDiscCache) +
		cache_pages * sizeof(struct DvmDiscCacheEntry));
	if (!disc)
		return inner_disc;

	void *data = aligned_alloc(LIBDVM_BUFFER_ALIGN,
				   cache_pages * sectors_per_page
					   << inner_disc->sector_shift);
	if (!data) {
		free(disc);
		return inner_disc;
	}

	memset(disc, 0, sizeof(struct DvmDiscCache));
	disc->base.vt = &s_dvmDiscCacheIface;
	disc->base.io_type = inner_disc->io_type;
	disc->base.features = inner_disc->features;
	disc->base.sector_shift = inner_disc->sector_shift;
	disc->base.num_sectors = inner_disc->num_sectors;
	__lock_init(disc->lock);
	dvmDiscAddUser(inner_disc);
	disc->inner = inner_disc;
	disc->data = (uint8_t *)data;
	disc->page_shift = 0;

	/* Calculate page shift (log2) */
	while ((1U << disc->page_shift) != sectors_per_page)
		disc->page_shift++;

	/* Initialize cache entries */
	disc->list.next = &disc->entries[0];
	disc->list.prev = &disc->entries[cache_pages - 1];
	for (unsigned int i = 0; i < cache_pages; i++) {
		struct DvmDiscCacheEntry *p = &disc->entries[i];

		p->link.next = (i + 1) < cache_pages ? &p[1] : NULL;
		p->link.prev = i ? &p[-1] : NULL;

		p->base_sector = LIBDVM_EMPTY_PAGE;
		p->dirty_start = sectors_per_page;
		p->dirty_end = 0;
	}

	return &disc->base;
}
