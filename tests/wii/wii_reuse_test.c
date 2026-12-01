/*
 * platforms/wii/reuse_dist.h on the host: the pager's reuse distances against
 * 1. a plain list (every operation, the read-ahead's and the decommit's
 *    forgets among them), and
 * 2. LRU pools of N + k frames over the same accesses: the faults that a pool
 *    of N saw with a distance under k are exactly the ones a pool of N + k
 *    does not have.
 */
#include <stdio.h>
#include <stdlib.h>

#include "reuse_dist.h"

static int g_fail, g_pass;
static void check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	ok ? ++g_pass : ++g_fail;
}

static uint32_t g_rng = 12345u;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}

/*
 * 1. against a plain list of the out pages, the last taken back first, at most
 *    cap long
 */
static void test_list(uint32_t cap, uint32_t pages, uint32_t ops)
{
	struct ReuseDist r;
	void *mem = malloc(reuse_bytes(cap));

	reuse_init(&r, cap, mem);
	uint32_t *ref = malloc(sizeof(uint32_t) * (cap + 1));
	uint32_t n = 0, bad = 0, backs = 0, fars = 0;

	for (uint32_t op = 0; op < ops; ++op) {
		uint32_t page = rnd() % pages, kind = rnd() % 8;
		uint32_t at = ~0u;

		for (uint32_t i = 0; i < n; ++i)
			if (ref[i] == page)
				at = i;
		/* taken back */
		if (kind < 4) {
			reuse_evicted(&r, page);
			if (at != ~0u)
				memmove(ref + at, ref + at + 1,
					(n - at - 1) * sizeof(*ref)),
					--n;
			memmove(ref + 1, ref, n * sizeof(*ref));
			ref[0] = page;
			if (++n > cap)
				n = cap;
			/* a fault */
		} else if (kind < 7) {
			uint32_t d = reuse_back(&r, page);

			bad += d != (at == ~0u ? REUSE_FAR : at);
			if (at != ~0u)
				memmove(ref + at, ref + at + 1,
					(n - at - 1) * sizeof(*ref)),
					--n, ++backs;
			else
				++fars;
			/* read ahead, or decommitted */
		} else {
			reuse_forget(&r, page);
			if (at != ~0u)
				memmove(ref + at, ref + at + 1,
					(n - at - 1) * sizeof(*ref)),
					--n;
		}
		bad += r.n != n;
	}
	char what[160];

	snprintf(
		what, sizeof(what),
		"%u operations on %u pages, %u nodes: every distance as the plain list's (%u found, %u not)",
		ops, pages, cap, backs, fars);
	check(bad == 0, what);
	free(ref);
	free(mem);
}

/*
 * an LRU pool of `frames` over the accesses: its faults (cold ones apart); with
 * `r`, each fault's distance counted into below[d] (d < kmax)
 */
static uint32_t lru(const uint32_t *acc, uint32_t nacc, uint32_t pages,
		    uint32_t frames, struct ReuseDist *r, uint32_t *below,
		    uint32_t kmax, uint32_t *cold)
{
	/* 0: not resident; else the access's number + 1 */
	uint64_t *last = calloc(pages, sizeof(*last));
	uint8_t *seen = calloc(pages, 1);
	uint32_t resident = 0, faults = 0;
	*cold = 0;
	for (uint32_t t = 0; t < nacc; ++t) {
		uint32_t p = acc[t];

		if (last[p]) {
			last[p] = t + 1u;
			continue;
		}
		if (!seen[p]) {
			seen[p] = 1;
			++*cold;
		} else {
			++faults;
			if (r) {
				uint32_t d = reuse_back(r, p);

				if (d < kmax)
					++below[d];
			}
		}
		/* the least recently used out */
		if (resident == frames) {
			uint32_t v = 0;
			uint64_t lo = ~0ull;

			for (uint32_t q = 0; q < pages; ++q)
				if (last[q] && last[q] < lo) {
					lo = last[q];
					v = q;
				}
			last[v] = 0;
			--resident;
			if (r)
				reuse_evicted(r, v);
		}
		last[p] = t + 1u;
		++resident;
	}
	free(last);
	free(seen);
	return faults;
}

/* 2. a hot set with a walk through a larger one and random touches beside */
static void test_lru(uint32_t frames, uint32_t cap, uint32_t pages,
		     uint32_t nacc)
{
	uint32_t *acc = malloc(sizeof(uint32_t) * nacc);
	uint32_t walk = 0;

	for (uint32_t t = 0; t < nacc; ++t) {
		uint32_t k = rnd() % 10;

		acc[t] = k < 5 ? rnd() % (frames / 2) :
			 k < 9 ? frames / 2 + (walk++ % (pages / 2)) :
				 rnd() % pages;
	}
	struct ReuseDist r;
	void *mem = malloc(reuse_bytes(cap));

	reuse_init(&r, cap, mem);
	uint32_t *below = calloc(cap, sizeof(*below));
	uint32_t cold;
	uint32_t base = lru(acc, nacc, pages, frames, &r, below, cap, &cold);
	uint32_t bad = 0, saved = 0, kbad = 0;

	for (uint32_t k = 1; k <= cap; k += k < 8 ? 1 : 7) {
		saved = 0;
		for (uint32_t d = 0; d < k; ++d)
			saved += below[d];
		uint32_t c2, more = lru(acc, nacc, pages, frames + k, NULL,
					NULL, 0, &c2);
		if (more != base - saved && !bad++)
			kbad = k,
			printf("  %u more frames: %u faults, the distances said %u - %u = %u\n",
			       k, more, base, saved, base - saved);
	}
	char what[200];

	snprintf(
		what, sizeof(what),
		"LRU, %u frames + 1..%u, %u pages, %u accesses (%u faults, %u cold, %u dropped): the faults the distances say each pool saves are the ones it does not have%s",
		frames, cap, pages, nacc, base, cold, r.dropped,
		bad ? " (first wrong at +k below)" : "");
	check(bad == 0, what);
	(void)kbad;
	free(below);
	free(mem);
	free(acc);
}

int main(void)
{
	test_list(16, 40, 200000);
	test_list(64, 300, 200000);
	test_list(1024, 900,
		  100000); /* (fewer pages than nodes: nothing dropped) */
	test_lru(96, 64, 400, 60000);
	test_lru(200, 128, 700, 40000);
	/* (every out page fits the list) */
	test_lru(64, 256, 300, 40000);
	{
		struct ReuseDist r;
		void *mem = malloc(reuse_bytes(4096));

		reuse_init(&r, 4096, mem);
		check(reuse_bytes(4096) <= 82u * 1024u,
		      "16 MB measured (4096 nodes) in 82 KB or less");
		free(mem);
	}
	printf("%d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
