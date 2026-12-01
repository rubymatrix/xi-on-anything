/*
 * platforms/wii/clean_ahead.h on the host: the write-behind cleaner's
 * decisions, and a model of the pager's clock with the cleaner in it.
 *
 * 1. The pure functions: which pages are candidates, the commit's verdicts, the
 *    pace against the game's faults, how many pages a pass takes.
 * 2. The model: no lost write in 1M random steps, and the mutation that skips
 *    the C bit's re-check must fail. Pages with
 *    a generation (the truth), frames, PTEs with R and C bits set by random
 *    loads and stores, a clock that writes changed victims and drops clean
 *    ones, a swap file of slots, decommits, PTEs given up for a full group
 *    (their C bit harvested into F_DIRTY), and the cleaner as its three steps
 *    (snapshot, write, commit) scheduled among the other operations, so that a
 *    store lands between any two of them. Every page the clock drops without a
 *    write must have its current generation in its slot; every page read back
 *    must hold its truth; at the end every page is read. With the C bit's
 *    re-check skipped (the mutation) the same run must lose writes. Also with
 *    random write failures, the cleaner's pages going back to dirty.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clean_ahead.h"

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	ok ? ++g_passed : ++g_failed;
}

static uint32_t g_rng = 2463534242u;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}

/* 1. the pure functions */
static void test_pure(void)
{
	struct CleanPage p = { CLEAN_F_DIRTY, 1, 0, 0 };

	check(clean_candidate(&p, 1),
	      "candidate: a framed changed page with no PTE (its C bit was harvested)");
	p = (struct CleanPage){ 0, 1, 1, CLEAN_PTE_C };
	check(clean_candidate(&p, 1), "candidate: the C bit alone");
	p = (struct CleanPage){ 0, 1, 1, 0 };
	check(!clean_candidate(&p, 1), "not a candidate: clean");
	p = (struct CleanPage){ CLEAN_F_DIRTY, 0, 0, 0 };
	check(!clean_candidate(&p, 1), "not a candidate: no frame");
	p = (struct CleanPage){ CLEAN_F_DIRTY | CLEAN_F_PIN, 1, 0, 0 };
	check(!clean_candidate(&p, 1), "not a candidate: pinned");
	p = (struct CleanPage){ CLEAN_F_DIRTY | CLEAN_F_BUSY, 1, 0, 0 };
	check(!clean_candidate(&p, 1), "not a candidate: moving");
	p = (struct CleanPage){ CLEAN_F_DIRTY | CLEAN_F_FREED, 1, 0, 0 };
	check(!clean_candidate(&p, 1), "not a candidate: inside a freed block");
	p = (struct CleanPage){ CLEAN_F_DIRTY | CLEAN_F_CLEANING, 1, 0, 0 };
	check(!clean_candidate(&p, 1),
	      "not a candidate: already being cleaned");
	p = (struct CleanPage){ CLEAN_F_DIRTY, 1, 1,
				CLEAN_PTE_R | CLEAN_PTE_C };
	check(!clean_candidate(&p, 1) && clean_candidate(&p, 0),
	      "referenced pages are skipped when the hardware keeps R (the clock skips them once)");

	check(clean_verdict(CLEAN_F_CLEANING, 1, 1, 0, 1) == CLEAN_CLEAN,
	      "verdict: nothing changed: clean");
	check(clean_verdict(CLEAN_F_CLEANING, 1, 0, 0, 1) == CLEAN_CLEAN,
	      "verdict: no PTE, not dirty: clean");
	check(clean_verdict(CLEAN_F_CLEANING, 1, 1, CLEAN_PTE_R, 1) ==
		      CLEAN_CLEAN,
	      "verdict: read only (R): clean");
	check(clean_verdict(CLEAN_F_CLEANING, 1, 1, CLEAN_PTE_C, 1) ==
		      CLEAN_REDIRTIED,
	      "verdict: the C bit set again: dirtied");
	check(clean_verdict(CLEAN_F_CLEANING | CLEAN_F_DIRTY, 1, 0, 0, 1) ==
		      CLEAN_REDIRTIED,
	      "verdict: F_DIRTY (the PTE went and its C bit was harvested): dirtied");
	check(clean_verdict(0, 1, 1, 0, 1) == CLEAN_LOST,
	      "verdict: the flag gone (decommit, discard): lost");
	check(clean_verdict(CLEAN_F_CLEANING, 0, 1, 0, 1) == CLEAN_LOST,
	      "verdict: another frame: lost");
	check(clean_verdict(CLEAN_F_CLEANING, 1, 1, CLEAN_PTE_C, 0) ==
		      CLEAN_CLEAN,
	      "the mutation (no C re-check) calls a dirtied page clean");

	check(clean_pace(0, 0) == CLEAN_GO, "pace: no fault in flight: go");
	check(clean_pace(1, 0) == CLEAN_WAIT && clean_pace(2, 3) == CLEAN_WAIT,
	      "pace: one or two faults: give way");
	check(clean_pace(2, CLEAN_MAX_SKIPS) == CLEAN_GO,
	      "pace: after the skips allowed, go (the cleaner is not starved by a fault or two)");
	check(clean_pace(3, 0) == CLEAN_STOP &&
		      clean_pace(9, CLEAN_MAX_SKIPS + 5) == CLEAN_STOP,
	      "pace: a queue over 2 is a freeze: stop, never forced");
	check(!clean_wanted(256, 256) && clean_wanted(255, 256) &&
		      !clean_wanted(0, 0),
	      "wanted: only with fewer free frames than the target");
	check(clean_take(7, 8, 32) == 0 && clean_take(8, 8, 32) == 8 &&
		      clean_take(23, 8, 32) == 16 &&
		      clean_take(100, 8, 32) == 32 &&
		      clean_take(100, 8, 30) == 24,
	      "take: whole groups, at most the stage's");
}

/* 2. the model */
#define NP 64u /* pages */
#define NF 20u /* frames */
#define NS 512u /* slots */
#define MODEL_N 8u /* the window and the group, scaled down */

struct Model {
	/* pages */
	uint32_t truth[NP]; /* the generation last stored (0: zeros) */
	int frame[NP]; /* -1 none */
	uint32_t flags[NP];
	int has_pte[NP];
	uint32_t w1[NP];
	int slot[NP]; /* -1 none */
	int committed[NP];
	/* frames */
	int page_of[NF];
	uint32_t content[NF]; /* the generation the frame holds */
	int nfree;
	int freelist[NF];
	uint32_t hand;
	/* swap */
	uint32_t swap[NS];
	uint8_t used[NS];
	/* the cleaner's batch in flight */
	int phase; /* 0 idle, 1 snapshotted, 2 written */
	uint32_t n, bpage[8], bframe[8], bslot[8], bbuf[8];
	uint8_t done[8];
	/* counts */
	uint32_t gen, lost, stale_reads, cleaned, dirtied, lostc, failed,
		wrote_sync, dropped_clean, batches, double_slot;
	int mutate, fail_writes;
};

static int slot_take_any(struct Model *m)
{
	for (uint32_t i = 0; i < NS; ++i) {
		uint32_t s = (rnd() + i) % NS;

		if (!m->used[s]) {
			m->used[s] = 1;
			return (int)s;
		}
	}
	return -1;
}

static void slot_free(struct Model *m, int s)
{
	if (s < 0)
		return;
	if (!m->used[s])
		++m->double_slot;
	m->used[s] = 0;
}

/* a PTE dropped: its C bit harvested into F_DIRTY */
static void pte_drop(struct Model *m, uint32_t p)
{
	if (m->has_pte[p] && (m->w1[p] & CLEAN_PTE_C))
		m->flags[p] |= CLEAN_F_DIRTY;
	m->has_pte[p] = 0;
	m->w1[p] = 0;
}

static void frame_give(struct Model *m, uint32_t p)
{
	int f = m->frame[p];

	m->page_of[f] = -1;
	m->freelist[m->nfree++] = f;
	m->frame[p] = -1;
}

/*
 * the clock: a victim's page written when changed, dropped when clean; checks
 * the drop of a clean page
 */
static int reclaim(struct Model *m)
{
	for (uint32_t step = 0; step < 3u * NF; ++step) {
		uint32_t f = m->hand;

		m->hand = (m->hand + 1u) % NF;
		if (m->page_of[f] < 0)
			continue;
		uint32_t p = (uint32_t)m->page_of[f];

		if (m->flags[p] &
		    (CLEAN_F_PIN | CLEAN_F_BUSY | CLEAN_F_CLEANING))
			continue;
		if (m->has_pte[p] && (m->w1[p] & CLEAN_PTE_R)) {
			m->w1[p] &= ~CLEAN_PTE_R;
			continue;
		}
		pte_drop(m, p);
		if (m->flags[p] & CLEAN_F_DIRTY) {
			int s = slot_take_any(m);

			if (s < 0)
				return 0;
			m->swap[s] = m->content[f];
			slot_free(m, m->slot[p]);
			m->slot[p] = s;
			m->flags[p] &= ~CLEAN_F_DIRTY;
			++m->wrote_sync;
		} else {
			/*
			 * a clean drop: the page's copy must be its current
			 * bytes (nothing, for a page never written: zeros)
			 */
			uint32_t have = m->slot[p] >= 0 ? m->swap[m->slot[p]] :
							  0u;
			if (have != m->content[f])
				++m->lost;
			++m->dropped_clean;
		}
		frame_give(m, p);
		return 1;
	}
	return 0;
}

static void fault_in(struct Model *m, uint32_t p)
{
	if (m->frame[p] >= 0) {
		/* (a frame without a PTE: mapped again, R and C clear) */
		if (!m->has_pte[p]) {
			m->has_pte[p] = 1;
			m->w1[p] = 0;
		}
		return;
	}
	while (!m->nfree)
		if (!reclaim(m))
			return;
	int f = m->freelist[--m->nfree];

	m->page_of[f] = (int)p;
	m->frame[p] = f;
	m->content[f] = m->slot[p] >= 0 ? m->swap[m->slot[p]] : 0u;
	if (m->content[f] != m->truth[p])
		++m->stale_reads;
	m->flags[p] &= ~CLEAN_F_DIRTY;
	m->has_pte[p] = 1;
	m->w1[p] = 0;
}

static void op_load(struct Model *m, uint32_t p)
{
	fault_in(m, p);
	if (m->frame[p] < 0)
		return;
	m->w1[p] |= CLEAN_PTE_R;
	if (m->content[m->frame[p]] != m->truth[p])
		++m->stale_reads;
}

static void op_store(struct Model *m, uint32_t p)
{
	fault_in(m, p);
	if (m->frame[p] < 0)
		return;
	m->truth[p] = ++m->gen;
	m->content[m->frame[p]] = m->truth[p];
	m->w1[p] |= CLEAN_PTE_R | CLEAN_PTE_C;
}

static void op_decommit(struct Model *m, uint32_t p)
{
	if (m->frame[p] >= 0) {
		pte_drop(m, p);
		frame_give(m, p);
	}
	slot_free(m, m->slot[p]);
	m->slot[p] = -1;
	m->flags[p] = 0;
	m->truth[p] = 0;
	m->has_pte[p] = 0;
}

/* the cleaner's three steps */
static void cl_snapshot(struct Model *m)
{
	uint32_t cand[NF], found = 0;

	for (uint32_t i = 0; i < NF && found < NF; ++i) {
		uint32_t f = (m->hand + i) % NF;

		if (m->page_of[f] < 0)
			continue;
		uint32_t p = (uint32_t)m->page_of[f];
		struct CleanPage cp = { m->flags[p], m->frame[p] >= 0,
					m->has_pte[p], m->w1[p] };
		if (clean_candidate(&cp, 1))
			cand[found++] = p;
	}
	uint32_t take = clean_take(found, MODEL_N, 8u);

	m->n = 0;
	for (uint32_t i = 0; i < take; ++i) {
		uint32_t p = cand[i];
		int s = slot_take_any(m);

		if (s < 0)
			break;
		/*
		 * (mutation: the bytes copied before the C bit is cleared, a
		 * store between them lost)
		 */
		if (m->mutate == 2) {
			m->bbuf[m->n] = m->content[m->frame[p]];
			if (rnd() & 1u)
				op_store(m, p);
		}
		if (m->has_pte[p])
			m->w1[p] &=
				~CLEAN_PTE_C; /* the C bit cleared first ... */
		m->flags[p] = (m->flags[p] & ~CLEAN_F_DIRTY) | CLEAN_F_CLEANING;
		m->bpage[m->n] = p, m->bframe[m->n] = (uint32_t)m->frame[p],
		m->bslot[m->n] = (uint32_t)s;
		if (m->mutate != 2)
			/* ... then the bytes copied */
			m->bbuf[m->n] = m->content[m->frame[p]];
		m->done[m->n] = 0;
		++m->n;
	}
	m->phase = m->n ? 1 : 0;
}

static void cl_write(struct Model *m)
{
	for (uint32_t i = 0; i < m->n; ++i)
		if (!m->fail_writes || rnd() % 4u) {
			m->swap[m->bslot[i]] = m->bbuf[i];
			m->done[i] = 1;
		}
	m->phase = 2;
}

static void cl_commit(struct Model *m)
{
	for (uint32_t i = 0; i < m->n; ++i) {
		uint32_t p = m->bpage[i];
		int v = clean_verdict(m->flags[p],
				      m->frame[p] == (int)m->bframe[i],
				      m->has_pte[p], m->w1[p], m->mutate != 1);
		if (v == CLEAN_CLEAN && !m->done[i])
			v = CLEAN_REDIRTIED;
		if (v == CLEAN_CLEAN) {
			/*
			 * (mutation: a commit that "marks the page clean" by
			 * clearing its changed bit too)
			 */
			if (m->mutate == 1)
				m->w1[p] &= ~CLEAN_PTE_C;
			slot_free(m, m->slot[p]);
			m->slot[p] = (int)m->bslot[i];
			m->flags[p] &= ~CLEAN_F_CLEANING;
			++m->cleaned;
		} else {
			slot_free(m, (int)m->bslot[i]);
			if (v == CLEAN_REDIRTIED) {
				m->flags[p] =
					(m->flags[p] & ~CLEAN_F_CLEANING) |
					CLEAN_F_DIRTY;
				if (m->done[i])
					++m->dirtied;
				else
					++m->failed;
			} else
				++m->lostc;
		}
	}
	++m->batches;
	m->phase = 0;
	m->n = 0;
}

static void model_run(struct Model *m, uint32_t steps, int mutate,
		      int fail_writes, uint32_t seed)
{
	memset(m, 0, sizeof(*m));
	g_rng = seed;
	m->mutate = mutate;
	m->fail_writes = fail_writes;
	for (uint32_t p = 0; p < NP; ++p) {
		m->frame[p] = -1;
		m->slot[p] = -1;
		m->committed[p] = 1;
	}
	for (uint32_t f = 0; f < NF; ++f) {
		m->page_of[f] = -1;
		m->freelist[m->nfree++] = (int)f;
	}
	for (uint32_t i = 0; i < steps; ++i) {
		uint32_t r = rnd() % 100u, p = rnd() % NP;

		if (r < 34)
			op_store(m, p);
		else if (r < 64)
			op_load(m, p);
		else if (r < 68) {
			if (m->has_pte[p] && m->frame[p] >= 0 &&
			    !(m->flags[p] & CLEAN_F_BUSY))
				/* (a PTE given up for a full group) */
				pte_drop(m, p);
		} else if (r < 70)
			op_decommit(m, p);
		else if (r < 72)
			m->w1[p] &= ~CLEAN_PTE_R; /* (the clock passed) */
		else if (r < 92) {
			/*
			 * the cleaner's next step, whichever it is at: stores
			 * and loads come between any two
			 */
			if (m->phase == 0)
				cl_snapshot(m);
			else if (m->phase == 1)
				cl_write(m);
			else
				cl_commit(m);
		} else
			reclaim(m);
	}
	if (m->phase == 1)
		cl_write(m);
	if (m->phase == 2)
		cl_commit(m);
	for (uint32_t p = 0; p < NP; ++p) /* every page read back */
		op_load(m, p);
}

static void test_model(void)
{
	static struct Model m;
	uint32_t bad = 0, cleaned = 0, dirtied = 0, batches = 0, lostc = 0,
		 failed = 0, drops = 0, ds = 0;
	for (uint32_t seed = 1; seed <= 8; ++seed) {
		model_run(&m, 125000u, 0, 0, seed * 2654435761u + 1u);
		bad += m.lost + m.stale_reads;
		ds += m.double_slot;
		cleaned += m.cleaned, dirtied += m.dirtied,
			batches += m.batches, lostc += m.lostc,
			drops += m.dropped_clean;
	}
	printf("INFO model, 1M steps over 8 seeds: %u batches, %u pages cleaned, %u changed again during the write, %u lost to a decommit, %u clean drops by the clock\n",
	       batches, cleaned, dirtied, lostc, drops);
	check(bad == 0,
	      "model: no lost write and no stale read in 1M random steps with the cleaner");
	check(ds == 0, "model: no slot freed twice");
	check(cleaned > 10000 && dirtied > 100 && lostc > 10,
	      "model: the run reached the cleaned, changed-again and lost paths");

	for (int mut = 1; mut <= 2; ++mut) {
		uint32_t mbad = 0;

		for (uint32_t seed = 1; seed <= 8; ++seed) {
			model_run(&m, 125000u, mut, 0, seed * 2654435761u + 1u);
			mbad += m.lost + m.stale_reads;
		}
		printf("INFO mutation %d (%s): %u lost writes or stale reads\n",
		       mut,
		       mut == 1 ?
			       "the C bit not re-checked, and a clean commit erases it" :
			       "the bytes copied before the C bit is cleared",
		       mbad);
		check(mbad > 0,
		      mut == 1 ?
			      "the mutation that skips the C bit re-check (its commit erasing the bit) fails" :
			      "the mutation that copies before it clears the C bit fails");
	}

	bad = failed = 0;
	for (uint32_t seed = 1; seed <= 8; ++seed) {
		model_run(&m, 125000u, 0, 1, seed * 2654435761u + 7u);
		bad += m.lost + m.stale_reads;
		failed += m.failed;
	}
	check(bad == 0 && failed > 100,
	      "model: write failures (a quarter of the calls) send the pages back to dirty, nothing lost");
}

int main(void)
{
	test_pure();
	test_model();
	printf("%d passed, %d failed\n", g_passed, g_failed);
	return g_failed ? 1 : 0;
}
