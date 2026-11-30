/*
 * The pager's faults by region (mmu_wii.c, shown in the beat with
 * FFXI_WII_FAULTMAP=1). A page's region comes from a short table the host
 * fills (the five Mcb heaps, the game's image). Other addresses are looked up
 * by 64 KB granule in the host heap (runtime/portable/gwin.c). Pure code,
 * tested by tests/wii_region_test.c.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

enum {
	XI_REG_CODE, /* the paged code region (instruction faults) */
	XI_REG_TEXT, /* FFXiMain's .text read as data */
	XI_REG_DATA, /* its .rdata, .data and .data1 */
	XI_REG_POL1, /* the POL1 section */
	/* the game's five Mcb heaps */
	XI_REG_HEAP_DATA,
	XI_REG_HEAP_ELEM,
	XI_REG_HEAP_EXTEND,
	XI_REG_HEAP_TEMP,
	XI_REG_HEAP_K6,
	/* a large host heap block with its own reservation */
	XI_REG_GH_LARGE,
	XI_REG_GH_SMALL, /* the host heap's small size classes (256 KB runs) */
	/* everything else: stacks, the guest's own reservations, FFXi.dll */
	XI_REG_OTHER,
	XI_REG_N
};

/* the names the beat prints, in order */
#define XI_REG_NAMES                                                \
	{ "code",   "text", "data", "pol1",	"dataheap", "elem", \
	  "extend", "temp", "k6",   "gh-large", "gh-small", "other" }

/* what the host's heap says of a granule (gwin_kind) */
#define XI_GWKIND_OTHER 0
#define XI_GWKIND_LARGE 1
#define XI_GWKIND_SMALL 2

struct XiMmuRegion {
	uint32_t lo, hi; /* [lo, hi) */
	uint32_t id; /* XI_REG_* */
};

#define XI_REG_MAX_RANGES 16

struct XiRegionMap {
	struct XiMmuRegion r[XI_REG_MAX_RANGES];
	uint32_t n;
	/* NULL: every other address is XI_REG_OTHER */
	uint8_t (*gwkind)(uint32_t ea);
};

/*
 * The region of ea: the first range holding it, else by the host heap's kind of
 * its granule, else other. The code region is the caller's (instruction faults
 * pass XI_REG_CODE themselves).
 */
static inline uint32_t region_of(const struct XiRegionMap *m, uint32_t ea)
{
	for (uint32_t i = 0; i < m->n; ++i)
		if (ea >= m->r[i].lo && ea < m->r[i].hi)
			return m->r[i].id;
	if (m->gwkind) {
		uint8_t k = m->gwkind(ea);

		if (k == XI_GWKIND_LARGE)
			return XI_REG_GH_LARGE;
		if (k == XI_GWKIND_SMALL)
			return XI_REG_GH_SMALL;
	}
	return XI_REG_OTHER;
}

/* Counters per region since start. The beat prints the differences. */
enum {
	XI_REGC_SLOW, /* slow faults (data) */
	XI_REGC_READ, /* faults that read the swap file */
	XI_REGC_WRITTEN, /* pages written to the swap file by the clock */
	/* freed-marked pages read back from swap */
	XI_REGC_FREED_IN,
	XI_REGC_FREED_OUT, /* freed-marked pages the clock wrote */
	XI_REGC_FIRST_LOAD, /* check: a marked page first touched by a load */
	XI_REGC_STALE, /* check: that page had nonzero contents */
	XI_REGC_N
};

/*
 * Writes the beat's "; regions ..." text for each region that changed since
 * was. Returns its length; out is "" when nothing changed.
 */
#include <stdio.h>
static inline size_t region_beat(char *out, size_t cap,
				 const uint32_t now[XI_REG_N][XI_REGC_N],
				 const uint32_t was[XI_REG_N][XI_REGC_N])
{
	static const char *const names[XI_REG_N] = XI_REG_NAMES;
	size_t n = 0;
	int first = 1;

	if (cap)
		out[0] = 0;
	for (uint32_t r = 0; r < XI_REG_N; ++r) {
		uint32_t d[XI_REGC_N], any = 0;

		for (uint32_t c = 0; c < XI_REGC_N; ++c)
			d[c] = now[r][c] - was[r][c], any |= d[c];
		if (!any || n >= cap)
			continue;
		int w = snprintf(out + n, cap - n, "%s %s %u/%u/%u",
				 first ? "; regions (slow/read/written):" : ",",
				 names[r], (unsigned int)d[XI_REGC_SLOW],
				 (unsigned int)d[XI_REGC_READ],
				 (unsigned int)d[XI_REGC_WRITTEN]);
		n += w > 0 ? (size_t)w : 0u;
		if (d[XI_REGC_FREED_IN] || d[XI_REGC_FREED_OUT]) {
			w = n < cap ?
				    snprintf(out + n, cap - n,
					     " freed %u in %u out",
					     (unsigned int)d[XI_REGC_FREED_IN],
					     (unsigned int)
						     d[XI_REGC_FREED_OUT]) :
				    0;
			n += w > 0 ? (size_t)w : 0u;
		}
		if (d[XI_REGC_FIRST_LOAD] || d[XI_REGC_STALE]) {
			w = n < cap ?
				    snprintf(
					    out + n, cap - n,
					    " check %u loads %u stale",
					    (unsigned int)d[XI_REGC_FIRST_LOAD],
					    (unsigned int)d[XI_REGC_STALE]) :
				    0;
			n += w > 0 ? (size_t)w : 0u;
		}
		first = 0;
	}
	return n < cap ? n : (cap ? cap - 1 : 0);
}
