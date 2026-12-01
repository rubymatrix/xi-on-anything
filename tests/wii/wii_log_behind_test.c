/*
 * platforms/wii/log_behind.h on the host: the ring's order and completeness
 * with several threads putting lines against a slow writer, a full ring (waits,
 * no loss), the writer's own lines dropped, the syncs, the close's drain.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log_behind.h"

static int g_failed, g_passed;
static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	ok ? ++g_passed : ++g_failed;
}

struct Env {
	pthread_mutex_t m;
	pthread_cond_t wake, room;
	char *file;
	size_t file_n, file_cap;
	int syncs_seen, slow_us, file_gone;
	struct XiLogBehind *r;
};

static uint64_t now_us(void *u)
{
	(void)u;
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static void lk(void *u)
{
	pthread_mutex_lock(&((struct Env *)u)->m);
}
static void ul(void *u)
{
	pthread_mutex_unlock(&((struct Env *)u)->m);
}
static void tw(struct Env *e, pthread_cond_t *c, uint32_t ms)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += (long)ms * 1000000L;
	t.tv_sec += t.tv_nsec / 1000000000L;
	t.tv_nsec %= 1000000000L;
	pthread_cond_timedwait(c, &e->m, &t);
}
static void sl(void *u, uint32_t ms)
{
	tw(u, &((struct Env *)u)->wake, ms);
}
static void wk(void *u)
{
	pthread_cond_signal(&((struct Env *)u)->wake);
}
static void wr(void *u, uint32_t ms)
{
	tw(u, &((struct Env *)u)->room, ms);
}
static void rm(void *u)
{
	pthread_cond_broadcast(&((struct Env *)u)->room);
}
static void *en(void *u)
{
	return ((struct Env *)u)->file_gone ? NULL :
					      (void *)((struct Env *)u)->file;
}
static void lv(void *u)
{
	(void)u;
}
static void wt(void *u, void *f, const char *b, uint32_t n)
{
	struct Env *e = u;
	(void)f;
	if (e->slow_us)
		usleep((useconds_t)e->slow_us);
	memcpy(e->file + e->file_n, b, n);
	e->file_n += n;
}
static void sy(void *u, void *f)
{
	(void)f;
	++((struct Env *)u)->syncs_seen;
}

static struct Env g_e;
static struct XiLogBehind g_r;
static struct XiLbOps g_o = { &g_e, lk, ul, sl, wk, wr,
			      rm,   en, lv, wt, sy, now_us };

static void *writer(void *a)
{
	(void)a;
	xi_lb_writer_main(&g_r, &g_o);
	return NULL;
}
#define THREADS 4
#define LINES 20000
static void *putter(void *a)
{
	long id = (long)a;

	for (int i = 0; i < LINES; ++i) {
		char l[64];
		int n = snprintf(l, sizeof(l), "t%ld %06d", id, i);

		xi_lb_line(&g_r, &g_o, l, (uint32_t)n, 0);
	}
	return NULL;
}

static void run(int ring, int slow_us, const char *what)
{
	memset(&g_e, 0, sizeof(g_e));
	pthread_mutex_init(&g_e.m, NULL), pthread_cond_init(&g_e.wake, NULL),
		pthread_cond_init(&g_e.room, NULL);
	g_e.file_cap = (size_t)THREADS * LINES * 16;
	g_e.file = malloc(g_e.file_cap);
	g_e.slow_us = slow_us;
	char *buf = malloc((size_t)ring);

	xi_lb_init(&g_r, buf, (uint32_t)ring);
	pthread_t w, p[THREADS];

	pthread_create(&w, NULL, writer, NULL);
	for (long i = 0; i < THREADS; ++i)
		pthread_create(&p[i], NULL, putter, (void *)i);
	for (int i = 0; i < THREADS; ++i)
		pthread_join(p[i], NULL);
	check(xi_lb_flush(&g_r, &g_o, 20000), what);
	pthread_mutex_lock(&g_e.m);
	g_r.stop = 1;
	pthread_cond_signal(&g_e.wake);
	pthread_mutex_unlock(&g_e.m);
	pthread_join(w, NULL);
	/* every line once, each thread's in order */
	int next[THREADS] = { 0 }, ok = 1;
	size_t at = 0;
	long total = 0;

	while (at < g_e.file_n) {
		long id;
		int i;
		int c = 0;

		if (sscanf(g_e.file + at, "t%ld %d%n", &id, &i, &c) < 2 ||
		    id < 0 || id >= THREADS || i != next[id]++) {
			ok = 0;
			break;
		}
		at += (size_t)c + 1;
		++total;
	}
	check(ok && total == (long)THREADS * LINES && g_r.dropped == 0,
	      "every line once, in each thread's order, none dropped");
	check(g_r.tail == g_r.head, "ring empty");
	printf("     waits %u (%llu us), pieces %u, syncs %u\n", g_r.waits,
	       (unsigned long long)g_r.wait_us, g_r.pieces, g_r.syncs);
	free(buf);
	free(g_e.file);
}

int main(void)
{
	run(256 * 1024, 0, "flush with a roomy ring");
	run(2048, 20, "flush with a small ring and a slow file");
	check(g_r.waits > 0, "the small ring made threads wait (no loss)");

	/*
	 * the writer's own line is dropped when there is no room, never waits
	 */
	char tiny[64];

	xi_lb_init(&g_r, tiny, 64);
	char big[60];

	memset(big, 'x', sizeof(big));
	check(xi_lb_put(&g_r, big, 60) == 1 && xi_lb_put(&g_r, big, 10) == 0,
	      "put: whole or nothing");
	memset(&g_e, 0, sizeof(g_e));
	pthread_mutex_init(&g_e.m, NULL), pthread_cond_init(&g_e.wake, NULL),
		pthread_cond_init(&g_e.room, NULL);
	check(xi_lb_line(&g_r, &g_o, big, 10, 1) == 0 && g_r.dropped == 1,
	      "the writer's own line with no room: dropped");

	/* the close's drain keeps order after a gone file */
	g_e.file_cap = 1024;
	g_e.file = malloc(1024);
	g_e.file_gone = 1;
	xi_lb_init(&g_r, tiny, 64);
	xi_lb_put(&g_r, "abc", 3);
	xi_lb_put(&g_r, "def", 3);
	xi_lb_drain(&g_r, &g_o, g_e.file);
	check(g_e.file_n == 8 && !memcmp(g_e.file, "abc\ndef\n", 8) &&
		      g_r.tail == g_r.head,
	      "drain writes what waits, in order");
	printf("%d passed, %d failed\n", g_passed, g_failed);
	return g_failed != 0;
}
