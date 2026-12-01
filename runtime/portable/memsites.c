/* Touched guest memory by allocation site. See memsites.h. */
#include "memsites.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gwin.h"
#include "plat.h"
#include "runtime.h"

int memsites_on;

#if defined(__linux__) && defined(RT_GUEST_WINDOW)
#include <sys/mman.h>

#define PAGE 4096u
/* Return addresses kept per site. The CRT's frames come first. */
#define CHAIN 10
#define SITES_MAX 65536u
/* Open addressing; a power of two. */
#define BLOCKS_CAP (1u << 22)
/* Reservations: one per 64 KB granule at most. */
#define RES_MAX 65536u
#define LABELS_MAX 32

struct Site {
	uint32_t ret[CHAIN];
	/* The last report's touched bytes; the live bytes allocated now. */
	uint64_t touched, live;
	uint32_t blocks, reservations;
};

struct MemBlock {
	/* p 0: empty; ~0u: deleted. */
	uint32_t p, size;
	/* Index + 1 into g_sites, or OWNER_LABEL | label. */
	uint32_t site;
};

/*
 * Reservation owners by granule: 0 none, site index + 1,
 * OWNER_LABEL | label, or OWNER_HEAP.
 */
#define OWNER_LABEL 0x80000000u
#define OWNER_HEAP 0x40000000u
static uint32_t g_res_owner[RES_MAX];
static uint32_t g_res_size[RES_MAX];

static struct Site *g_sites;
static uint32_t g_nsites;
static struct MemBlock *g_blocks;
static uint32_t g_nblocks;
static const char *g_labels[LABELS_MAX] = {
	"runtime (no guest caller, no label)"
};
static uint64_t g_label_touched[LABELS_MAX];
static uint32_t g_nlabels = 1;
static uint32_t g_lock;
static char g_path[512];
static uint64_t g_peak, g_last_ns;

/* The site of the shim call in progress (index + 1), or 0. */
static RT_TLS uint32_t t_site;
static RT_TLS uint32_t t_label;

static void lock(void)
{
	while (plat_atomic_cas32(&g_lock, 0, 1) != 0)
		plat_yield();
}

static void unlock(void)
{
	plat_atomic_cas32(&g_lock, 1, 0);
}

static int is_code(uint32_t a)
{
	return (a >= rt_image_lo && a < rt_image_hi) ||
	       (a >= 0x0F000000u && a < 0x0F100000u);
}

__attribute__((constructor)) static void memsites_init(void)
{
	const char *e = getenv("FFXI_MEM_SITES");

	if (!e || !*e)
		return;
	snprintf(g_path, sizeof(g_path), "%s", e);
	g_sites = calloc(SITES_MAX, sizeof(*g_sites));
	g_blocks = calloc(BLOCKS_CAP, sizeof(*g_blocks));
	if (!g_sites || !g_blocks)
		return;
	memsites_on = 1;
}

static uint32_t site_for(const uint32_t *ret)
{
	uint32_t h = 2166136261u;

	for (int i = 0; i < CHAIN; ++i)
		h = (h ^ ret[i]) * 16777619u;
	for (uint32_t n = 0, i = h & (SITES_MAX - 1); n < SITES_MAX;
	     ++n, i = (i + 1) & (SITES_MAX - 1)) {
		struct Site *s = &g_sites[i];

		if (!s->ret[0]) {
			memcpy(s->ret, ret, sizeof(s->ret));
			++g_nsites;
			return i + 1;
		}
		if (!memcmp(s->ret, ret, sizeof(s->ret)))
			return i + 1;
	}
	return 0;
}

void memsites_enter(Guest *g)
{
	uint32_t ret[CHAIN] = { 0 };
	int n = 0;

	if (!memsites_on)
		return;
	/*
	 * The return address of the call into the shim, then code addresses
	 * further up the stack. A scan, since the game's frames need not
	 * have frame pointers.
	 */
	for (uint32_t a = g->esp; n < CHAIN && a < g->esp + 8192u; a += 4) {
		uint32_t v;

		if (!gwin_is_committed(a))
			break;
		v = rd32(a);
		if (is_code(v) && (n == 0 || v != ret[n - 1]))
			ret[n++] = v;
	}
	lock();
	t_site = site_for(ret);
	unlock();
}

void memsites_leave(void)
{
	t_site = 0;
}

void memsites_label(const char *label)
{
	uint32_t i = 1;

	if (!memsites_on)
		return;
	if (!label) {
		t_label = 0;
		return;
	}
	lock();
	while (i < g_nlabels && strcmp(g_labels[i], label))
		++i;
	if (i == g_nlabels && g_nlabels < LABELS_MAX)
		g_labels[g_nlabels++] = label;
	t_label = i < LABELS_MAX ? i : 0;
	unlock();
}

static uint32_t owner_now(void)
{
	if (t_site)
		return t_site;
	return OWNER_LABEL | t_label;
}

void memsites_reserved(uint32_t addr, uint32_t size, int heap_internal)
{
	uint32_t g = addr >> 16;

	if (!memsites_on)
		return;
	lock();
	g_res_owner[g] = heap_internal ? OWNER_HEAP : owner_now();
	g_res_size[g] = size;
	if (!heap_internal && t_site) {
		g_sites[t_site - 1].reservations++;
		g_sites[t_site - 1].live += size;
	}
	unlock();
}

void memsites_released(uint32_t addr)
{
	uint32_t g = addr >> 16, o;

	if (!memsites_on)
		return;
	lock();
	o = g_res_owner[g];
	if (o && !(o & (OWNER_LABEL | OWNER_HEAP))) {
		g_sites[o - 1].reservations--;
		g_sites[o - 1].live -= g_res_size[g];
	}
	g_res_owner[g] = 0;
	g_res_size[g] = 0;
	unlock();
}

static uint32_t block_hash(uint32_t p)
{
	return (p * 2654435761u) & (BLOCKS_CAP - 1);
}

void memsites_block(uint32_t p, uint32_t size)
{
	if (!memsites_on || !p)
		return;
	lock();
	if (g_nblocks < BLOCKS_CAP - BLOCKS_CAP / 4) {
		uint32_t i = block_hash(p), owner;

		while (g_blocks[i].p && g_blocks[i].p != ~0u &&
		       g_blocks[i].p != p)
			i = (i + 1) & (BLOCKS_CAP - 1);
		if (g_blocks[i].p != p) {
			++g_nblocks;
		} else if (!(g_blocks[i].site & OWNER_LABEL)) {
			/* A realloc in place: the old record goes. */
			g_sites[g_blocks[i].site - 1].blocks--;
			g_sites[g_blocks[i].site - 1].live -= g_blocks[i].size;
		}
		owner = owner_now();
		g_blocks[i].p = p;
		g_blocks[i].size = size;
		g_blocks[i].site = owner;
		if (!(owner & OWNER_LABEL)) {
			g_sites[owner - 1].blocks++;
			g_sites[owner - 1].live += size;
		}
	}
	unlock();
}

void memsites_unblock(uint32_t p)
{
	uint32_t i;

	if (!memsites_on || !p)
		return;
	lock();
	i = block_hash(p);
	while (g_blocks[i].p && g_blocks[i].p != p)
		i = (i + 1) & (BLOCKS_CAP - 1);
	if (g_blocks[i].p == p) {
		uint32_t owner = g_blocks[i].site;

		if (!(owner & OWNER_LABEL)) {
			g_sites[owner - 1].blocks--;
			g_sites[owner - 1].live -= g_blocks[i].size;
		}
		/* Deleted, so the probe chain stays whole. */
		g_blocks[i].p = ~0u;
		--g_nblocks;
	}
	unlock();
}

/* --- the report --- */

/* [page] touched and committed */
static uint8_t *g_resident;

static uint64_t scan_resident(uint32_t top)
{
	static unsigned char vec[1024];
	uint32_t pages = top / PAGE;
	uint64_t n = 0;

	if (!g_resident)
		g_resident = malloc(0x100000u); /* 4 GB / 4 KB */
	if (!g_resident)
		return 0;
	memset(g_resident, 0, pages);
	for (uint32_t a = 0; a < top; a += sizeof(vec) * PAGE) {
		uint32_t len = top - a < sizeof(vec) * PAGE ?
				       top - a :
				       (uint32_t)sizeof(vec) * PAGE;

		if (mincore(GUEST_PTR(a), len, vec) != 0)
			continue;
		for (uint32_t i = 0; i < len / PAGE; ++i)
			if ((vec[i] & 1) && gwin_is_committed(a + i * PAGE)) {
				g_resident[a / PAGE + i] = 1;
				++n;
			}
	}
	return n * PAGE;
}

static uint64_t touched_in(uint32_t p, uint32_t size)
{
	uint64_t n = 0;

	for (uint32_t a = p, end = p + size; a < end;) {
		uint32_t next = (a & ~(PAGE - 1)) + PAGE;

		if (next > end || next == 0)
			next = end;
		if (g_resident[a / PAGE])
			n += next - a;
		a = next;
	}
	return n;
}

static int by_touched(const void *a, const void *b)
{
	const struct Site *x = *(const struct Site *const *)a;
	const struct Site *y = *(const struct Site *const *)b;

	return x->touched < y->touched ? 1 : x->touched > y->touched ? -1 : 0;
}

static void report_sites(FILE *f)
{
	struct Site **order = malloc(SITES_MAX * sizeof(*order));
	uint64_t shown = 0, all = 0;
	uint32_t n = 0;

	if (!order)
		return;
	for (uint32_t i = 0; i < SITES_MAX; ++i)
		if (g_sites[i].ret[0] || g_sites[i].touched)
			order[n++] = &g_sites[i];
	qsort(order, n, sizeof(*order), by_touched);
	fprintf(f,
		"\nsites by touched bytes (touched MB, live MB, blocks, reservations, the return-address chain):\n");
	for (uint32_t i = 0; i < n && i < 80; ++i) {
		struct Site *s = order[i];

		if (!s->touched)
			break;
		shown += s->touched;
		fprintf(f, "  %8.2f %8.2f %7u %4u ", s->touched / 1048576.0,
			s->live / 1048576.0, s->blocks, s->reservations);
		for (int k = 0; k < CHAIN && s->ret[k]; ++k)
			fprintf(f, " %08x", s->ret[k]);
		fprintf(f, "\n");
	}
	for (uint32_t i = 0; i < n; ++i)
		all += order[i]->touched;
	fprintf(f,
		"  (the %u sites shown hold %.1f MB of the %.1f MB sites touched)\n",
		n < 80 ? n : 80, shown / 1048576.0, all / 1048576.0);
	free(order);
}

static void report(uint64_t total, uint32_t top)
{
	uint64_t heap_pages = 0, heap_blocks = 0;
	FILE *f;

	for (uint32_t i = 0; i < SITES_MAX; ++i)
		g_sites[i].touched = 0;
	memset(g_label_touched, 0, sizeof(g_label_touched));
	/* Reservations owned whole. */
	for (uint32_t g = 0; g < RES_MAX; ++g) {
		uint32_t o = g_res_owner[g];
		uint64_t t;

		if (!o)
			continue;
		t = touched_in(g << 16, g_res_size[g]);
		if (o == OWNER_HEAP)
			heap_pages += t;
		else if (o & OWNER_LABEL)
			g_label_touched[o & 0xFFu] += t;
		else
			g_sites[o - 1].touched += t;
	}
	/* Heap blocks, byte for byte on their pages. */
	for (uint32_t i = 0; i < BLOCKS_CAP; ++i) {
		struct MemBlock *b = &g_blocks[i];
		uint64_t t;

		if (!b->p || b->p == ~0u)
			continue;
		t = touched_in(b->p, b->size);
		heap_blocks += t;
		if (b->site & OWNER_LABEL)
			g_label_touched[b->site & 0xFFu] += t;
		else
			g_sites[b->site - 1].touched += t;
	}
	f = fopen(g_path, "w");
	if (!f)
		return;
	fprintf(f,
		"touched guest memory at its peak so far: %.1f MB (window top %08x)\n",
		total / 1048576.0, top);
	fprintf(f, "sites %u, live heap blocks %u\n\n", g_nsites, g_nblocks);
	fprintf(f,
		"heap pages touched %.1f MB, of which live blocks %.1f MB, slack %.1f MB\n",
		heap_pages / 1048576.0, heap_blocks / 1048576.0,
		(heap_pages > heap_blocks ? heap_pages - heap_blocks : 0) /
			1048576.0);
	fprintf(f, "\nlabels (the runtime's own):\n");
	for (uint32_t i = 0; i < g_nlabels; ++i)
		if (g_label_touched[i])
			fprintf(f, "  %8.2f MB  %s\n",
				g_label_touched[i] / 1048576.0, g_labels[i]);
	report_sites(f);
	fclose(f);
}

/*
 * The guest pages referenced since the last call: the kernel's referenced
 * bits summed over the guest window's mappings in /proc/self/smaps, then
 * cleared. This is the working set a console that pages to disk must hold:
 * a page touched once at load and never again is not in it.
 */
static uint64_t referenced_since(void)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	uintptr_t lo = (uintptr_t)GUEST_PTR(0), hi = lo + 0x100000000ull;
	char line[512];
	int in = 0;
	uint64_t kb = 0;
	FILE *c;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		unsigned long a, b;

		if (sscanf(line, "%lx-%lx ", &a, &b) == 2 &&
		    strchr(line, '-') < strchr(line, ' '))
			in = a >= lo && b <= hi + 4096u;
		else if (in && !strncmp(line, "Referenced:", 11))
			kb += strtoull(line + 11, NULL, 10);
	}
	fclose(f);
	c = fopen("/proc/self/clear_refs", "w");
	if (c) {
		fputs("1", c);
		fclose(c);
	}
	return kb * 1024u;
}

void memsites_frame(void)
{
	static uint64_t ws_peak;
	uint64_t now, ws, total;
	GwinStats s;

	if (!memsites_on)
		return;
	now = rt_monotonic_ns();
	if (now - g_last_ns < 15000000000ull)
		return;
	g_last_ns = now;
	gwin_stats(&s);
	ws = referenced_since();
	if (ws > ws_peak)
		ws_peak = ws;
	rt_log("[memsites] working set: %.1f MB of guest memory referenced in the last 15 s (peak %.1f MB)\n",
	       ws / 1048576.0, ws_peak / 1048576.0);
	lock();
	total = scan_resident(s.top);
	if (total > g_peak + (1u << 20)) {
		g_peak = total;
		report(total, s.top);
		rt_log("[memsites] %.1f MB touched: report written to %s\n",
		       total / 1048576.0, g_path);
	}
	unlock();
}

#else
void memsites_enter(Guest *g)
{
	(void)g;
}

void memsites_leave(void)
{
}

void memsites_label(const char *label)
{
	(void)label;
}

void memsites_reserved(uint32_t addr, uint32_t size, int heap_internal)
{
	(void)addr;
	(void)size;
	(void)heap_internal;
}

void memsites_released(uint32_t addr)
{
	(void)addr;
}

void memsites_block(uint32_t p, uint32_t size)
{
	(void)p;
	(void)size;
}

void memsites_unblock(uint32_t p)
{
	(void)p;
}

void memsites_frame(void)
{
}
#endif
