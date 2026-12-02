/*
 * host/resfree.h against a model of the game's resource forest: counts that
 * walk up the parents as SubRef does, locks, a file in load (bit 15), and
 * handles in a pool whose slots are reused. Prints the same lines on either
 * byte order.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "resfree.h"

static int g_pass, g_fail;
#define CHECK(c)                                                        \
	do {                                                            \
		if (c)                                                  \
			g_pass++;                                       \
		else {                                                  \
			g_fail++;                                       \
			fprintf(stderr, "%s:%d: FAILED %s\n", __FILE__, \
				__LINE__, #c);                          \
		}                                                       \
	} while (0)

#define N 96
struct M {
	int alive, parent; /* parent index or -1 */
	uint16_t word; /* count (15 bits) and bit 15 */
	uint8_t lock;
	uint32_t res, handle; /* the resource's address, its slot */
	uint64_t zero_ms; /* when SubRef last took it to 0 as a root */
};

struct Model {
	struct M m[N];
	uint32_t next_res;
	uint32_t slot_res[N]; /* what a slot holds: 0 free */
	struct Rf rf;
	uint64_t now;
	uint32_t destroyed, bad;
};

static uint32_t slot_addr(int s)
{
	return 0x1000u + 4u * (uint32_t)s;
}
static int slot_of(uint32_t h)
{
	return (int)((h - 0x1000u) / 4u);
}

static void make(struct Model *w, int i, int parent)
{
	struct M *m = &w->m[i];

	memset(m, 0, sizeof(*m));
	m->alive = 1;
	m->parent = parent;
	m->res = w->next_res;
	w->next_res += 0x100u;
	m->handle = slot_addr(i);
	w->slot_res[i] = m->res;
}

static int idx_of_res(struct Model *w, uint32_t h, uint32_t res)
{
	int s = slot_of(h);

	if (s < 0 || s >= N || w->slot_res[s] != res || !w->m[s].alive)
		return -1;
	return s;
}

static int facts(void *c, uint32_t h, uint32_t res, struct RfFacts *f)
{
	struct Model *w = c;
	int i = idx_of_res(w, h, res);

	memset(f, 0, sizeof(*f));
	if (i < 0)
		return 1;
	f->valid = 1;
	f->root = w->m[i].parent < 0;
	f->word = w->m[i].word;
	f->lock = w->m[i].lock;
	return 1;
}

static void kill_tree(struct Model *w, int i)
{
	w->m[i].alive = 0;
	w->slot_res[i] = 0;
	for (int k = 0; k < N; ++k)
		if (w->m[k].alive && w->m[k].parent == i)
			kill_tree(w, k);
}

/*
 * The game's destroy-if-unreferenced: refuses a count, a lock and a
 * non-root. The model also checks what rf decided.
 */
static void destroy(void *c, uint32_t h)
{
	struct Model *w = c;
	int i = slot_of(h);
	struct M *m = &w->m[i];

	if (!m->alive || m->parent >= 0 || (m->word & 0x7fffu) ||
	    (m->lock & 4u)) {
		++w->bad; /* the game would refuse: rf must not have asked */
		return;
	}
	if (m->word & 0x8000u)
		++w->bad; /* a file in load: rf's own rule */
	++w->destroyed;
	kill_tree(w, i);
}

/*
 * SubRef: decrement the resource and each parent up to the root, then the
 * hook at the exit.
 */
static void subref(struct Model *w, int i)
{
	int r = i;

	for (;;) {
		struct M *m = &w->m[r];

		if (m->word & 0x7fffu)
			m->word = (uint16_t)((m->word & 0x8000u) |
					     ((m->word - 1u) & 0x7fffu));
		if (m->parent < 0)
			break;
		r = m->parent;
	}
	if (!(w->m[r].word & 0x7fffu)) {
		w->m[r].word &= 0x7fffu; /* (bit 15 cleared at 0) */
		w->m[r].zero_ms = w->now;
		/* the hook: a root at 0 with a handle naming it */
		rf_note(&w->rf, w->m[r].handle, w->m[r].res, w->now);
	}
}

static void addref(struct Model *w, int i)
{
	for (int r = i;; r = w->m[r].parent) {
		w->m[r].word =
			(uint16_t)((w->m[r].word & 0x8000u) |
				   (((w->m[r].word & 0x7fffu) + 1u) & 0x7fffu));
		if (w->m[r].parent < 0)
			break;
	}
}

static uint32_t rnd_state = 12345u;
static uint32_t rnd(void)
{
	rnd_state = rnd_state * 1664525u + 1013904223u;
	return rnd_state >> 8;
}

static int live_pick(struct Model *w)
{
	for (int t = 0; t < 40; ++t) {
		int i = (int)(rnd() % N);

		if (w->m[i].alive)
			return i;
	}
	return -1;
}

static void world(struct Model *w, uint32_t grace)
{
	memset(w, 0, sizeof(*w));
	w->next_res = 0x100000u;
	rf_init(&w->rf, grace);
	for (int i = 0; i < N; ++i)
		make(w, i, -1);
	for (int i = 0; i < N; ++i) /* a forest: about a third are children */
		if (i > 0 && rnd() % 3 == 0)
			w->m[i].parent =
				(int)(rnd() % (uint32_t)
				      /* (a parent of lower index: no cycle) */
				      i);
}

static void frame_check(struct Model *w, uint32_t grace, int busy)
{
	struct RfOps ops = { w, facts, destroy, busy, 0 };
	/* what the model says is eligible at this hook, before it runs */
	int want[N];

	for (int i = 0; i < N; ++i) {
		struct M *m = &w->m[i];
		int tracked = 0;

		for (int k = 0; k < w->rf.n; ++k)
			tracked |= w->rf.q[k].handle == m->handle &&
				   w->rf.q[k].res == m->res;
		want[i] = m->alive && tracked && m->parent < 0 && !m->word &&
			  !(m->lock & 4u) && w->now - m->zero_ms >= grace &&
			  !busy;
	}
	rf_frame(&w->rf, w->now, &ops);
	for (int i = 0; i < N; ++i)
		if (want[i])
			CHECK(!w->m[i].alive &&
			      "an eligible root is destroyed at its frame");
}

static void soak(uint32_t grace, int rounds, uint32_t seed, int busy_rule)
{
	struct Model *w = malloc(sizeof(*w));

	rnd_state = seed;
	world(w, grace);
	for (int f = 0; f < rounds; ++f) {
		w->now += 16;
		for (int k = 0; k < 12; ++k) {
			int i = live_pick(w);

			if (i < 0)
				break;
			switch (rnd() % 10) {
			case 0:
			case 1:
			case 2:
				addref(w, i);
				break;
			case 3:
			case 4:
			case 5:
			case 6:
				if (w->m[i].word & 0x7fffu)
					subref(w, i);
				break;
			case 7:
				w->m[i].lock ^= 4u;
				break;
			case 8:
				w->m[i].word ^= 0x8000u;
				break;
			/*
			 * a resource made new in a freed slot, or one that
			 * stays
			 */
			default:
				for (int s = 0; s < N; ++s)
					if (!w->m[s].alive) {
						make(w, s,
						     (rnd() & 1u) ?
							     -1 :
							     live_pick(w));
						break;
					}
			}
		}
		frame_check(w, grace, busy_rule && (f % 7 == 0));
	}
	CHECK(w->bad == 0);
	printf("%s grace %u: %u destroyed, freed %u refused %u revived %u locked %u loading %u stale %u notroot %u busy %u, noted %u full %u most %u\n",
	       __func__, grace, w->destroyed, w->rf.by[RF_FREED],
	       w->rf.by[RF_REFUSED], w->rf.by[RF_REVIVED], w->rf.by[RF_LOCKED],
	       w->rf.by[RF_LOADING], w->rf.by[RF_STALE], w->rf.by[RF_NOTROOT],
	       w->rf.by[RF_BUSY], w->rf.noted, w->rf.full, w->rf.most);
	CHECK(w->destroyed == w->rf.by[RF_FREED]);
	free(w);
}

/* one by one */
static void unit(void)
{
	struct Model *w = malloc(sizeof(*w));

	rnd_state = 1;
	world(w, 0);
	for (int i = 0; i < N; ++i)
		w->m[i].parent = -1;
	struct RfOps ops = { w, facts, destroy, 0, 0 };

	/* a root released to 0 is destroyed at the next frame, not before */
	addref(w, 3);
	subref(w, 3);
	CHECK(w->m[3].alive && w->rf.n == 1);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(!w->m[3].alive && w->rf.by[RF_FREED] == 1 && w->rf.n == 0);

	/*
	 * revived by an AddRef before the frame: dropped, alive; the next
	 * release queues it again
	 */
	addref(w, 4);
	subref(w, 4);
	addref(w, 4);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(w->m[4].alive && w->rf.by[RF_REVIVED] == 1);
	subref(w, 4);
	rf_frame(&w->rf, w->now + 1, &ops);
	CHECK(!w->m[4].alive);

	/* locked: not destroyed, and dropped */
	addref(w, 5);
	w->m[5].lock = 4;
	subref(w, 5);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(w->m[5].alive && w->rf.by[RF_LOCKED] == 1 && w->rf.n == 0);

	/* in load (bit 15 set, kept by a hit's Load): not destroyed */
	addref(w, 6);
	w->m[6].word |= 0x8000u;
	w->m[6].word &= (uint16_t)~0u;
	{
		/*
		 * SubRef clears bit 15 at 0; the model's hook ran after that,
		 * so set it again as a load that began after
		 */
		subref(w, 6);
		w->m[6].word |= 0x8000u;
	}
	rf_frame(&w->rf, w->now, &ops);
	CHECK(w->m[6].alive && w->rf.by[RF_LOADING] == 1);

	/*
	 * a child released to 0 queues its root only when the root reaches 0
	 * too
	 */
	for (int i = 8; i < 12; ++i)
		w->m[i].parent = -1;
	w->m[9].parent = 8;
	addref(w, 9); /* 9 and 8 at 1 */
	subref(w, 9);
	CHECK(w->rf.n == 1 && w->rf.q[0].handle == w->m[8].handle);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(!w->m[8].alive && !w->m[9].alive &&
	      w->rf.by[RF_FREED] ==
		      3); /* (3: 1 from before, the root now: 3 counted) */

	/* a child kept by another holder keeps the root: count above 0 */
	w->m[10].parent = -1;
	w->m[11].parent = 10;
	addref(w, 11);
	addref(w, 10);
	subref(w, 11);
	CHECK(w->rf.n == 0 &&
	      w->m[10].alive); /* (the root is at 1: nothing noted) */
	subref(w, 10);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(!w->m[10].alive && !w->m[11].alive);

	/* grace: kept until it has passed, revived inside it */
	rf_init(&w->rf, 100);
	addref(w, 20);
	subref(w, 20);
	rf_frame(&w->rf, w->now + 50, &ops);
	CHECK(w->m[20].alive && w->rf.n == 1 && w->rf.kept_grace == 1);
	addref(w, 20);
	rf_frame(&w->rf, w->now + 60, &ops);
	CHECK(w->m[20].alive && w->rf.n == 0 && w->rf.by[RF_REVIVED] == 1);
	subref(w, 20);
	rf_frame(&w->rf, w->now + 99, &ops);
	/* (released at now: 99 ms is inside the grace) */
	CHECK(w->m[20].alive);
	rf_frame(&w->rf, w->now + 100, &ops);
	CHECK(!w->m[20].alive);

	/*
	 * the same release noted twice stamps once; a slot reused while queued
	 * is stale
	 */
	rf_init(&w->rf, 0);
	addref(w, 30);
	subref(w, 30);
	rf_note(&w->rf, w->m[30].handle, w->m[30].res, w->now);
	CHECK(w->rf.n == 1);
	kill_tree(w, 30);
	make(w, 30, -1); /* a new resource in the slot: another address */
	rf_frame(&w->rf, w->now, &ops);
	CHECK(w->m[30].alive && w->rf.by[RF_STALE] == 1);

	/*
	 * a full queue loses the note and counts it; a busy frame keeps the
	 * queue
	 */
	rf_init(&w->rf, 0);
	for (uint32_t i = 0; i < RF_QUEUE + 5; ++i)
		rf_note(&w->rf, 0x9000u + 4 * i, 0x200000u + i * 0x100u, 1);
	CHECK(w->rf.n == RF_QUEUE && w->rf.full == 5 && w->rf.most == RF_QUEUE);
	struct RfOps busy = { w, facts, destroy, 1, 0 };

	rf_frame(&w->rf, 10,
		 /* (all stale: dropped before the busy rule is reached) */
		 &busy);
	CHECK(w->rf.n == 0);
	addref(w, 40);
	subref(w, 40);
	rf_frame(&w->rf, w->now, &busy);
	CHECK(w->m[40].alive && w->rf.n == 1 && w->rf.by[RF_BUSY] == 1);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(!w->m[40].alive);
	/* no memory alert: kept, then destroyed once the alert is up */
	struct RfOps calm = { w, facts, destroy, 0, 1 };

	make(w, 41, -1);
	addref(w, 41);
	subref(w, 41);
	rf_frame(&w->rf, w->now, &calm);
	rf_frame(&w->rf, w->now, &calm);
	CHECK(w->m[41].alive && w->rf.n == 1 && w->rf.by[RF_CALM] == 2);
	rf_frame(&w->rf, w->now, &ops);
	CHECK(!w->m[41].alive && w->rf.n == 0);
	/*
	 * a root noted, then given a parent before the frame: not a root, left
	 * alone
	 */
	rf_init(&w->rf, 0);
	make(w, 50, -1);
	make(w, 51, -1);
	addref(w, 50);
	subref(w, 50);
	CHECK(w->rf.n == 1);
	w->m[50].parent = 51;
	rf_frame(&w->rf, w->now, &ops);
	CHECK(w->m[50].alive && w->rf.by[RF_NOTROOT] == 1 && w->rf.n == 0);
	free(w);
}

int main(void)
{
	unit();
	soak(0, 20000, 7u, 0);
	soak(0, 20000, 8u, 1);
	soak(48, 20000, 9u, 0);
	soak(500, 20000, 10u, 1);
	printf("resfree-test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail != 0;
}
