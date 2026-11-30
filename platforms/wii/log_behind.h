/*
 * The card's log, written behind the threads that log (FFXI_WII_LOGBEHIND,
 * on by default). The engine has no libogc calls so the host can test it:
 * tests/wii_log_behind_test.c (build_wii.py logbehind-test). app_wii.c gives
 * it its lock, its waits and the log's FILE, and runs the writer thread.
 *
 * Why: writing the log on the logging thread made the game's thread wait for
 * the SD card. Every 2 s it flushed and synced the file, and a card's small
 * writes take 2-10 ms, sometimes hundreds. IOS does the transfer, so the CPU
 * sat idle for those waits.
 *
 * How: a line is copied into a ring and the thread goes on. The writer runs
 * at LWP 65, just above the game's 64, because below a busy game it never
 * runs. It wakes every XI_LB_WAKE_MS, or when XI_LB_WAKE_BYTES wait, writes
 * the ring into the FILE a piece at a time, and syncs once XI_LB_SYNC_MS
 * have passed or when asked (xi_wii_card_sync). Bytes reach the file in the
 * order they went in: a piece leaves the ring only once it is in the file.
 *
 * Nothing is dropped. A line that finds no room waits for it, except on the
 * writer's own thread, which would wait for itself: there it is dropped and
 * counted. The close (log_close) writes what is left itself (xi_lb_drain)
 * once the writer is out of the file.
 */
#pragma once

#include <stdint.h>
#include <string.h>

/* the ring's bytes (a power of two): ~50 s of the crowd's 5 KB a second */
#define XI_LB_RING (256u * 1024u)
/* what one write into the file takes out of the ring at most */
#define XI_LB_PIECE 4096u
/* a line that leaves this much waiting wakes the writer */
#define XI_LB_WAKE_BYTES (16u * 1024u)
#define XI_LB_WAKE_MS 250u /* else the writer wakes this often */
/* the file synced at least this often while written (as xi_vlogf did) */
#define XI_LB_SYNC_MS 2000u
/* a line waiting for room looks again this often */
#define XI_LB_ROOM_MS 50u

struct XiLbOps {
	void *user;
	/* the ring's lock: only copies run under it */
	void (*lock)(void *user);
	void (*unlock)(void *user);
	/*
	 * the lock held: the writer asleep until wake() or `ms`; a thread
	 * waiting for room or a sync until room() or `ms`
	 */
	void (*sleep)(void *user, uint32_t ms);
	void (*wake)(void *user);
	void (*wait_room)(void *user, uint32_t ms);
	void (*room)(void *user); /* every thread in wait_room woken */
	/*
	 * the file, counted as a writer inside it (app_wii.c log_enter), or
	 * NULL: the log closing, closed, or the way out under way; leave()
	 * after
	 */
	void *(*enter)(void *user);
	void (*leave)(void *user);
	/* into the FILE (newlib's buffer) */
	void (*write)(void *user, void *file, const char *bytes, uint32_t n);
	/* fflush and fsync: to the card */
	void (*sync)(void *user, void *file);
	uint64_t (*now_us)(void *user);
};

struct XiLogBehind {
	char *buf;
	uint32_t size; /* a power of two */
	/*
	 * the bytes put and written out since the start, wrapping: [tail, head)
	 * wait (the lock)
	 */
	uint32_t head, tail;
	/*
	 * the tail when the last sync began: the bytes before it are on the
	 * card (the lock)
	 */
	uint32_t synced;
	/* a sync at the writer's next round, written or not (the lock) */
	int sync_asked;
	/* bytes written into the file since the last sync (the lock) */
	int dirty;
	int stop; /* the writer's loop returns (the lock) */
	/* enter() gave no file: the close writes the rest (the lock) */
	int gone;
	uint64_t synced_us; /* when the last sync ended (the writer's) */
	/*
	 * counts (the lock): the lines and bytes put; the lines that waited for
	 * room, their time; the writer's own lines that found none (dropped);
	 * the most bytes waiting; the pieces written, the syncs, their longest;
	 * the writer's time in the file's writes and syncs (the card's, mostly)
	 */
	uint32_t lines, waits, dropped, peak, pieces, syncs;
	uint64_t bytes, wait_us, write_us, sync_us, sync_max_us;
};

static inline uint32_t xi_lb_used(const struct XiLogBehind *r)
{
	return r->head - r->tail;
}

static inline void xi_lb_init(struct XiLogBehind *r, char *buf, uint32_t size)
{
	memset(r, 0, sizeof(*r));
	r->buf = buf;
	r->size = size;
}

/*
 * One line and its newline into the ring, whole, or 0: no room, nothing put.
 * The caller holds the lock.
 */
static inline int xi_lb_put(struct XiLogBehind *r, const char *line, uint32_t n)
{
	if (n + 1u > r->size - xi_lb_used(r))
		return 0;
	uint32_t at = r->head & (r->size - 1u),
		 first = n < r->size - at ? n : r->size - at;
	memcpy(r->buf + at, line, first);
	memcpy(r->buf, line + first, n - first);
	r->buf[(r->head + n) & (r->size - 1u)] = '\n';
	r->head += n + 1u;
	++r->lines;
	r->bytes += n + 1u;
	if (xi_lb_used(r) > r->peak)
		r->peak = xi_lb_used(r);
	return 1;
}

/*
 * The next piece waiting, contiguous in the ring (what follows the ring's end
 * is the next piece): its bytes, at most `max`; 0 when nothing waits. The lock
 * held; the piece stays the writer's until xi_lb_consume (a line put meanwhile
 * goes after head, never into it).
 */
static inline uint32_t xi_lb_peek(const struct XiLogBehind *r, const char **p,
				  uint32_t max)
{
	uint32_t used = xi_lb_used(r);

	if (!used)
		return 0;
	uint32_t at = r->tail & (r->size - 1u),
		 n = used < r->size - at ? used : r->size - at;
	*p = r->buf + at;
	return n < max ? n : max;
}

static inline void xi_lb_consume(struct XiLogBehind *r, uint32_t n)
{
	r->tail += n;
}

/*
 * A thread's line: into the ring, waiting for room when it has none, but on the
 * writer's own thread (`writer`: a line made inside its write), which drops it
 * (counted). 1 put, 0 dropped. The lock is taken here.
 */
static inline int xi_lb_line(struct XiLogBehind *r, const struct XiLbOps *o,
			     const char *line, uint32_t n, int writer)
{
	if (n + 1u > r->size)
		n = r->size -
		    1u; /* a line longer than the ring: keep its head */
	o->lock(o->user);
	uint64_t t0 = 0;
	int put;

	while (!(put = xi_lb_put(r, line, n))) {
		if (writer || r->gone) {
			/*
			 * The writer would wait for itself, or the file is
			 * closed and nothing will make room.
			 */
			++r->dropped;
			break;
		}
		if (!t0) {
			t0 = o->now_us(o->user);
			++r->waits;
		}
		o->wake(o->user);
		o->wait_room(o->user, XI_LB_ROOM_MS);
	}
	if (t0)
		r->wait_us += o->now_us(o->user) - t0;
	if (put && xi_lb_used(r) >= XI_LB_WAKE_BYTES)
		o->wake(o->user);
	o->unlock(o->user);
	return put;
}

/*
 * The writer's round, the lock held on entry and on return: every piece waiting
 * written into the file, then a sync when one was asked or the file was written
 * and XI_LB_SYNC_MS have passed since the last. No file (the close under way):
 * the round ends, gone set, the rest left for the close's xi_lb_drain.
 */
static inline void xi_lb_round(struct XiLogBehind *r, const struct XiLbOps *o)
{
	for (;;) {
		const char *p = NULL;
		uint32_t n = xi_lb_peek(r, &p, XI_LB_PIECE);
		uint64_t now = o->now_us(o->user);
		int sync = !n && (r->sync_asked ||
				  (r->dirty &&
				   now - r->synced_us >=
					   (uint64_t)XI_LB_SYNC_MS * 1000u));
		if (!n && !sync)
			return;
		/* With n 0, every byte put before a sync is in the file. */
		uint32_t upto = r->tail;

		o->unlock(o->user);
		void *f = o->enter(o->user);

		if (!f) {
			o->lock(o->user);
			r->gone = 1;
			/* Wake threads waiting for room or a sync. */
			o->room(o->user);
			return;
		}
		if (n)
			o->write(o->user, f, p, n);
		else
			o->sync(o->user, f);
		uint64_t t1 = o->now_us(o->user);

		o->lock(o->user);
		if (n) {
			/*
			 * Out of the ring before leave(): once the close sees
			 * no writer inside, the tail it reads is the file's.
			 */
			xi_lb_consume(r, n);
			r->dirty = 1;
			++r->pieces;
			r->write_us += t1 - now;
		} else {
			r->synced = upto;
			r->dirty = 0;
			r->sync_asked = 0;
			r->synced_us = t1;
			++r->syncs;
			r->sync_us += t1 - now;
			if (t1 - now > r->sync_max_us)
				r->sync_max_us = t1 - now;
		}
		o->room(o->user);
		o->leave(o->user);
	}
}

/*
 * The writer's thread: rounds until stop, asleep between them. The lock is
 * taken here.
 */
static inline void xi_lb_writer_main(struct XiLogBehind *r,
				     const struct XiLbOps *o)
{
	o->lock(o->user);
	while (!r->stop) {
		xi_lb_round(r, o);
		if (r->stop)
			break;
		o->sleep(o->user, XI_LB_WAKE_MS);
	}
	o->unlock(o->user);
}

/*
 * Every line put before this call on the card: a sync asked and waited for,
 * `ms` at most (the writer busy with a card that does not answer, or gone). 1
 * done. Not on the writer's own thread. The lock is taken here.
 */
static inline int xi_lb_flush(struct XiLogBehind *r, const struct XiLbOps *o,
			      uint32_t ms)
{
	o->lock(o->user);
	uint32_t target = r->head;

	r->sync_asked = 1;
	o->wake(o->user);
	uint64_t t0 = o->now_us(o->user);

	while ((int32_t)(r->synced - target) < 0 && !r->gone &&
	       o->now_us(o->user) - t0 < (uint64_t)ms * 1000u)
		o->wait_room(o->user, XI_LB_ROOM_MS);
	int done = (int32_t)(r->synced - target) >= 0;

	o->unlock(o->user);
	return done;
}

/*
 * A sync at the writer's next round, not waited for (the beat's writer: the
 * card's log up to date for a hang)
 */
static inline void xi_lb_ask_sync(struct XiLogBehind *r,
				  const struct XiLbOps *o)
{
	o->lock(o->user);
	r->sync_asked = 1;
	o->wake(o->user);
	o->unlock(o->user);
}

/*
 * The close's: what waits written into `file` on the calling thread, once no
 * writer is inside the file (the caller's log_close has seen to that); the
 * bytes counted as written. The lock is taken here.
 */
static inline void xi_lb_drain(struct XiLogBehind *r, const struct XiLbOps *o,
			       void *file)
{
	o->lock(o->user);
	r->gone = 1;
	const char *p;
	uint32_t n;

	while ((n = xi_lb_peek(r, &p, XI_LB_PIECE)) != 0) {
		o->write(o->user, file, p, n);
		xi_lb_consume(r, n);
		++r->pieces;
	}
	o->room(o->user);
	o->unlock(o->user);
}
