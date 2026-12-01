/*
 * platforms/wii/net_ring.h on the host: the log stream's ring and records
 * (net_stream.c) against a model of the listener (tools/wii_net_run.py's
 * Stream.unframe: a record kept when its checksum holds and its offset is the
 * next wanted, one below counted as repeated, one above as a gap; a
 * connection's bytes not yet a whole record dropped when the next connection
 * comes). With --dump <dir> it also writes one run's connections as the
 * listener would receive them, for wii_net_ring_listener_test.py to feed to the
 * listener itself.
 *
 * Cases: a backlog sent whole; a send failing part-way (the records not sent
 * stay, the next connection sends them from their offset: no gap, nothing
 * twice); a failed send whose bytes IOS had partly or wholly delivered; the
 * ring's wrap with failures at its end; FFXI_WII_STREAMOLD's way (the rest of
 * the stretch lost, the listener blind to it); a record IOS took and never
 * delivered (a gap the listener sees: not recoverable without WLNET3); a file
 * whose send fails, sent again whole; and a long random run of lines, sends and
 * failures (every line once, in order). Each record ends at a line's end, so no
 * reconnect cuts a line in two for the listener (which reads each connection's
 * lines afresh: `splits`). And the file queue's tries, the exit line's end, a
 * file whose size ftell cannot give.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int g_ftell_fail; /* (check_ftell: the size not to be had) */
static long test_ftell(FILE *f)
{
	return g_ftell_fail ? -1L : ftell(f);
}
#define XI_NET_FTELL(f) test_ftell(f)

#include "net_ring.h"

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

/* a growing byte buffer */
struct Buf {
	uint8_t *p;
	size_t n, cap;
};

static void buf_add(struct Buf *b, const void *p, size_t n)
{
	if (b->n + n > b->cap) {
		b->cap = (b->n + n) * 2 + 256;
		b->p = (uint8_t *)realloc(b->p, b->cap);
	}
	memcpy(b->p + b->n, p, n);
	b->n += n;
}

static void buf_free(struct Buf *b)
{
	free(b->p);
	memset(b, 0, sizeof(*b));
}

/* the listener (tools/wii_net_run.py's unframe) */
struct Listener {
	struct Buf raw; /* this connection's bytes not yet a whole record */
	struct Buf got; /* the payloads kept, in order */
	uint32_t expected, repeated, bad, gaps, connections;
	/*
	 * a connection given up inside a line: the listener's Stream for the
	 * next one starts afresh, so the line's head is lost and its rest
	 * logged as a line of its own (splits: a line that fit a record;
	 * long_splits: one longer than a record, which cannot be helped)
	 */
	uint32_t splits, long_splits;
	size_t checked; /* (got's bytes when the last connection ended) */
	FILE *dump; /* (--dump: this connection's bytes as received) */
	const char *dump_dir;
};

static uint32_t hex(const uint8_t *p, int n, int *ok)
{
	uint32_t v = 0;

	for (int i = 0; i < n; ++i) {
		int c = p[i], d = c >= '0' && c <= '9' ? c - '0' :
				  c >= 'a' && c <= 'f' ? c - 'a' + 10 :
							 -1;
		if (d < 0)
			*ok = 0;
		v = v << 4 | (uint32_t)(d < 0 ? 0 : d);
	}
	return v;
}

static void unframe(struct Listener *l)
{
	for (;;) {
		size_t at = 0;

		while (at + 1 < l->raw.n &&
		       !(l->raw.p[at] == 0x02 && l->raw.p[at + 1] == 'R'))
			++at;
		if (at + 1 >= l->raw.n) {
			/* (no mark: keep the last byte, it may start one) */
			if (l->raw.n > 1)
				memmove(l->raw.p, l->raw.p + l->raw.n - 1, 1),
					l->raw.n = 1;
			return;
		}
		memmove(l->raw.p, l->raw.p + at, l->raw.n - at);
		l->raw.n -= at;
		if (l->raw.n < XI_NET_REC_HEAD)
			return;
		const uint8_t *h = l->raw.p + 2;
		int ok = 1;
		uint32_t off = hex(h, 8, &ok), len = hex(h + 9, 4, &ok),
			 crc = hex(h + 14, 8, &ok);
		ok = ok && h[8] == ' ' && h[13] == ' ' &&
		     l->raw.p[XI_NET_REC_HEAD - 1] == '\n' && len > 0 &&
		     len <= 4096;
		if (!ok) {
			++l->bad;
			memmove(l->raw.p, l->raw.p + 1, l->raw.n - 1),
				--l->raw.n;
			continue;
		}
		if (l->raw.n < XI_NET_REC_HEAD + len)
			return;
		const uint8_t *payload = l->raw.p + XI_NET_REC_HEAD;

		if (xi_net_crc32(payload, len) != crc) {
			++l->bad;
			memmove(l->raw.p, l->raw.p + 1, l->raw.n - 1),
				--l->raw.n;
			continue;
		}
		if (off == l->expected) {
			buf_add(&l->got, payload, len);
			l->expected += len;
		} else if (off < l->expected)
			++l->repeated;
		else
			++l->gaps, buf_add(&l->got, payload, len),
				l->expected = off + len;
		size_t used = XI_NET_REC_HEAD + len;

		memmove(l->raw.p, l->raw.p + used, l->raw.n - used);
		l->raw.n -= used;
	}
}

static void deliver(struct Listener *l, const void *p, size_t n)
{
	if (l->dump)
		fwrite(p, 1, n, l->dump);
	buf_add(&l->raw, p, n);
	unframe(l);
}

/*
 * the program's next connection: what the last one left short of a record is
 * gone (wii_net_run.py: a new Stream)
 */
static void connect_again(struct Listener *l)
{
	if (l->got.n != l->checked && l->got.p[l->got.n - 1] != '\n') {
		size_t part = 0;

		while (part < l->got.n && l->got.p[l->got.n - 1 - part] != '\n')
			++part;
		if (part < XI_NET_REC_MAX)
			++l->splits;
		else
			++l->long_splits;
	}
	l->checked = l->got.n;
	l->raw.n = 0;
	++l->connections;
	if (l->dump_dir) {
		if (l->dump)
			fclose(l->dump);
		char path[512];

		snprintf(path, sizeof(path), "%s/conn%u.bin", l->dump_dir,
			 (unsigned int)l->connections);
		/*
		 * (one folder a case: wii_net_ring_listener_test.py reads
		 * each)
		 */
		l->dump = fopen(path, "wb");
		static const char hello[] = "HELLO WLNET2 ringtest\n";

		if (l->dump)
			fwrite(hello, 1, sizeof(hello) - 1, l->dump);
	}
}

static void listener_free(struct Listener *l)
{
	if (l->dump)
		fclose(l->dump);
	buf_free(&l->raw);
	buf_free(&l->got);
}

/* the socket: what each send does, by its number */
enum {
	OK, /* sent whole */
	FAIL, /* nothing went, the send failed */
	PART, /* IOS took a part (delivered) and the send failed */
	/* IOS took it all (delivered), yet the send failed (the stall timer) */
	WHOLE,
	LOST, /* the send said it went, and it never arrived */
};

struct Sock {
	struct Listener *l;
	uint32_t sends; /* the sends made so far */
	const int *plan; /* plan[i] for send i (OK past its end) */
	uint32_t plan_n;
	uint32_t seed; /* random: a failure now and then, when nonzero */
	uint32_t locks; /* lock(1)/lock(0) balance */
	uint32_t lens[64]; /* the payload's bytes of send i (the first 64) */
	/*
	 * records with a newline in them that do not end at one (a line cut by
	 * its record)
	 */
	uint32_t midcuts;
};

static uint32_t rnd(uint32_t *s)
{
	*s ^= *s << 13, *s ^= *s >> 17, *s ^= *s << 5;
	return *s;
}

static int sock_send(void *ctx, const uint8_t *rec, uint32_t n)
{
	struct Sock *s = (struct Sock *)ctx;
	uint32_t i = s->sends++;
	int what = i < s->plan_n ? s->plan[i] : OK;
	uint32_t len = n - XI_NET_REC_HEAD;

	if (i < 64u)
		s->lens[i] = len;
	if (rec[n - 1] != '\n' && memchr(rec + XI_NET_REC_HEAD, '\n', len))
		++s->midcuts;
	if (s->seed) {
		uint32_t r = rnd(&s->seed) % 100u;

		what = r < 6 ? FAIL : r < 9 ? PART : r < 11 ? WHOLE : OK;
	}
	switch (what) {
	case OK:
		deliver(s->l, rec, n);
		return 1;
	case FAIL:
		return 0;
	case PART:
		deliver(s->l, rec, n / 2);
		return 0;
	case WHOLE:
		deliver(s->l, rec, n);
		return 0;
	default:
		return 1; /* LOST */
	}
}

static void sock_lock(void *ctx, int on)
{
	struct Sock *s = (struct Sock *)ctx;

	s->locks += on ? 1u : (uint32_t)-1;
}

/* the program's side */
struct Prog {
	struct XiNetRing r;
	uint32_t offset;
	struct Buf sent; /* the lines the ring took, as their bytes */
	uint32_t dropped, line;
};

static void prog_init(struct Prog *p, uint32_t size)
{
	memset(p, 0, sizeof(*p));
	p->r.buf = (char *)malloc(size);
	p->r.size = size;
}

static void prog_free(struct Prog *p)
{
	free(p->r.buf);
	buf_free(&p->sent);
}

/*
 * a line of len bytes (at least 12): its number, then filler that changes with
 * it
 */
static int prog_line(struct Prog *p, uint32_t len)
{
	char text[4096];

	if (len > sizeof(text) - 1)
		len = sizeof(text) - 1;
	int n = snprintf(text, sizeof(text), "line %06u ",
			 (unsigned int)p->line);
	for (uint32_t i = (uint32_t)n; i < len; ++i)
		text[i] = (char)('a' + (p->line * 7u + i) % 26u);
	if ((uint32_t)n < len)
		n = (int)len;
	++p->line;
	if (!xi_net_ring_put(&p->r, text, (size_t)n, 0)) {
		++p->dropped;
		return 0;
	}
	buf_add(&p->sent, text, (size_t)n);
	buf_add(&p->sent, "\n", 1);
	return 1;
}

/*
 * the stream thread's loop over one connection: the ring sent until it is empty
 * or a send fails
 */
static int prog_send(struct Prog *p, struct Sock *s, int old)
{
	struct XiNetRingIo io = { sock_send, sock_lock, s };
	int ok = 1;

	while (ok && p->r.head != p->r.tail)
		ok = xi_net_ring_send(&p->r, p->r.head, &p->offset, old, &io);
	return ok;
}

/*
 * the records the ring would send now if all went: their payload sizes into
 * lens (on a copy of the ring)
 */
static uint32_t prog_dry(const struct Prog *p, uint32_t *lens, uint32_t max)
{
	struct Prog q = *p;

	q.r.buf = (char *)malloc(p->r.size);
	memcpy(q.r.buf, p->r.buf, p->r.size);
	memset(&q.sent, 0, sizeof(q.sent));
	struct Listener l = { 0 };
	struct Sock s = { &l, 0, NULL, 0, 0, 0, { 0 }, 0 };

	connect_again(&l);
	prog_send(&q, &s, 0);
	uint32_t n = s.sends < max ? s.sends : max;

	memcpy(lens, s.lens, n * sizeof(*lens));
	free(q.r.buf);
	listener_free(&l);
	return n;
}

static int same(const struct Buf *a, const struct Buf *b)
{
	return a->n == b->n && (!a->n || !memcmp(a->p, b->p, a->n));
}

/* the cases */
static void check_whole(void)
{
	struct Prog p;
	struct Listener l = { 0 };

	prog_init(&p, 64u << 10);
	connect_again(&l);
	for (int i = 0; i < 300; ++i)
		prog_line(&p, 20u + (uint32_t)(i * 37) % 300u);
	struct Sock s = { &l, 0, NULL, 0, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);

	check(ok && same(&l.got, &p.sent) && !l.gaps && !l.repeated && !l.bad,
	      "a backlog of 300 lines sent whole: every byte once, in order");
	check(p.r.head == p.r.tail && p.offset == l.expected && s.locks == 0,
	      "the ring empty after it, the offset the listener's, the lock given back each time");
	prog_free(&p);
	listener_free(&l);
}

static void check_partial(int what, const char *name)
{
	struct Prog p;
	struct Listener l = { 0 };

	prog_init(&p, 64u << 10);
	connect_again(&l);
	while (xi_net_ring_used(&p.r) < 5u * XI_NET_REC_MAX + 300u)
		prog_line(&p, 100);
	uint32_t backlog = xi_net_ring_used(&p.r);
	int plan[] = { OK, OK, what };
	struct Sock s = { &l, 0, plan, 3, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);
	char text[200];
	uint32_t two = s.lens[0] + s.lens[1];

	snprintf(
		text, sizeof(text),
		"%s at the third record: the send reports it, the two sent left the ring, the rest stays (%u of %u bytes)",
		name, (unsigned int)xi_net_ring_used(&p.r),
		(unsigned int)backlog);
	check(!ok && xi_net_ring_used(&p.r) == backlog - two &&
		      p.offset == two && two > XI_NET_REC_MAX,
	      text);
	connect_again(&l);
	ok = prog_send(&p, &s, 0);
	snprintf(
		text, sizeof(text),
		"%s, then the next connection: every line once, in order, no gap (repeated %u, bad %u)",
		name, (unsigned int)l.repeated, (unsigned int)l.bad);
	check(ok && same(&l.got, &p.sent) && !l.gaps && p.offset == l.expected,
	      text);
	snprintf(
		text, sizeof(text),
		"%s: each record ends at a line's end, so the listener, reading the next connection's lines afresh, has no line cut in two (splits %u, records cut in a line %u)",
		name, (unsigned int)l.splits, (unsigned int)s.midcuts);
	check(!l.splits && !s.midcuts, text);
	if (what == WHOLE)
		check(l.repeated == 1,
		      "the record IOS had delivered whole, sent again: the listener drops the copy (repeated 1)");
	prog_free(&p);
	listener_free(&l);
}

/*
 * the last record short (the ring's lines at the time), its send failed after
 * IOS delivered it, and lines come before the next connection: sent again as it
 * was, not longer (the listener drops a record whose offset it has had, and the
 * new lines in a longer one would go with it)
 */
static void check_again(int what, const char *name)
{
	struct Prog p;
	struct Listener l = { 0 };

	prog_init(&p, 64u << 10);
	connect_again(&l);
	while (xi_net_ring_used(&p.r) < 2u * XI_NET_REC_MAX + 300u)
		prog_line(&p, 100);
	int plan[] = { OK, OK, what };
	struct Sock s = { &l, 0, plan, 3, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);
	uint32_t again = p.r.again;

	for (int i = 0; i < 30; ++i)
		prog_line(&p, 100);
	connect_again(&l);
	ok = !ok && prog_send(&p, &s, 0);
	char text[240];

	snprintf(
		text, sizeof(text),
		"%s at the last, short record (%u bytes), lines since: sent again as it was, then the rest; every line once, no gap (repeated %u)",
		name, (unsigned int)again, (unsigned int)l.repeated);
	check(ok && again > 0 && again < XI_NET_REC_MAX &&
		      same(&l.got, &p.sent) && !l.gaps && p.r.again == 0 &&
		      !l.splits && !s.midcuts,
	      text);
	prog_free(&p);
	listener_free(&l);
}

static void check_wrap(void)
{
	/*
	 * a small ring whose head has gone round: the records run across the
	 * ring's end (gathered, so as to end at a line's end); failures at the
	 * record across the end and at the first after it
	 */
	for (int k = 0; k < 2; ++k) {
		struct Prog p;
		struct Listener l = { 0 };

		prog_init(&p, 5000u);
		connect_again(&l);
		struct Sock s0 = { &l, 0, NULL, 0, 0, 0, { 0 }, 0 };

		while (p.r.head < 3500u)
			prog_line(&p, 60);
		prog_send(&p, &s0, 0); /* (the tail near the end) */
		while (p.r.head > 1000u)
			prog_line(&p, 60); /* (round past the end) */
		while (p.r.head < 2500u && xi_net_ring_used(&p.r) < 4000u)
			prog_line(&p, 60);
		uint32_t tail = p.r.tail, to_end = 5000u - tail;
		uint32_t lens[64], n = prog_dry(&p, lens, 64), c = 0,
				   before = 0;
		while (c < n && before + lens[c] < to_end)
			/* (c: the record that reaches the ring's end) */
			before += lens[c++];
		int crosses = c < n && before + lens[c] > to_end;
		int plan[8] = { OK, OK, OK, OK, OK, OK, OK, OK };

		if (c + (uint32_t)k < 8u)
			plan[c + (uint32_t)k] = FAIL;
		if (k)
			before += lens[c];
		struct Sock s = { &l, 0, plan, 8, 0, 0, { 0 }, 0 };
		int ok = prog_send(&p, &s, 0);
		char text[200];

		snprintf(
			text, sizeof(text),
			"wrap: a failure at the %s record (tail %u, %u bytes to the ring's end): the tail stops at it",
			k ? "first after the one across the end" :
			    "one across the ring's end",
			(unsigned int)tail, (unsigned int)to_end);
		check(!ok && crosses && c + (uint32_t)k < 8u &&
			      p.r.tail == (tail + before) % 5000u,
		      text);
		connect_again(&l);
		ok = prog_send(&p, &s, 0);
		snprintf(
			text, sizeof(text),
			"wrap: then the next connection sends the rest: every line once, in order, none cut in two (%u lines)",
			(unsigned int)p.line);
		check(ok && same(&l.got, &p.sent) && !l.gaps && !p.dropped &&
			      !l.splits && !s.midcuts && !s0.midcuts,
		      text);
		prog_free(&p);
		listener_free(&l);
	}
}

static void check_old(void)
{
	struct Prog p;
	struct Listener l = { 0 };

	prog_init(&p, 64u << 10);
	connect_again(&l);
	while (xi_net_ring_used(&p.r) < 5u * XI_NET_REC_MAX + 300u)
		prog_line(&p, 100);
	uint32_t backlog = xi_net_ring_used(&p.r);
	int plan[] = { OK, OK, FAIL };
	struct Sock s = { &l, 0, plan, 3, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 1);

	check(!ok && p.r.head == p.r.tail && p.offset == 2u * XI_NET_REC_MAX,
	      "FFXI_WII_STREAMOLD=1: the failed stretch leaves the ring whole, the offset only past what went");
	for (int i = 0; i < 20; ++i)
		prog_line(&p, 100);
	connect_again(&l);
	ok = prog_send(&p, &s, 1);
	uint32_t lost = (uint32_t)(p.sent.n - l.got.n);
	char text[200];

	snprintf(
		text, sizeof(text),
		"FFXI_WII_STREAMOLD=1: %u of the %u bytes lost, and the listener sees no gap",
		(unsigned int)lost, (unsigned int)backlog);
	check(ok && lost == backlog - 2u * XI_NET_REC_MAX && l.gaps == 0 &&
		      l.expected == p.offset,
	      text);
	prog_free(&p);
	listener_free(&l);
}

static void check_lost(void)
{
	struct Prog p;
	struct Listener l = { 0 };

	prog_init(&p, 64u << 10);
	connect_again(&l);
	while (xi_net_ring_used(&p.r) < 4u * XI_NET_REC_MAX)
		prog_line(&p, 100);
	int plan[] = { OK, LOST, OK };
	struct Sock s = { &l, 0, plan, 3, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);

	check(ok && l.gaps == 1 && p.sent.n - l.got.n == s.lens[1] && !l.splits,
	      "a record IOS took and never delivered: lost (no acknowledgements yet), but the listener now counts the gap");
	prog_free(&p);
	listener_free(&l);
}

/*
 * a file whose send fails at its fourth record, as `what` (nothing taken; a
 * part delivered; delivered whole yet answered as failed), then the next
 * connection: the ring's lines, the file again whole, more lines. The failed
 * record's offset is spent, so the lines after it are never taken for a copy of
 * it (delivered whole: no gap; not: one gap, in the file the listener has cut
 * anyway). dir: the connections written there (--dump)
 */
static void check_file(int what, const char *name, const char *dir)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/ringtest_file.bin", dir ? dir : ".");
	FILE *f = fopen(path, "wb");

	if (!f) {
		check(0, "file: the test's file could not be written");
		return;
	}
	struct Buf content = { 0 };
	uint32_t seed = 12345;

	for (int i = 0; i < 5000; ++i) {
		uint8_t c = (uint8_t)rnd(&seed);

		buf_add(&content, &c, 1);
	}
	fwrite(content.p, 1, content.n, f);
	fclose(f);
	struct Prog p;
	struct Listener l = { 0 };

	l.dump_dir = dir;
	prog_init(&p, 64u << 10);
	connect_again(&l);
	for (int i = 0; i < 30; ++i)
		prog_line(&p, 80);
	struct Sock s = { &l, 0, NULL, 0, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);
	struct XiNetRingIo io = { sock_send, sock_lock, &s };
	char piece[1500];
	int plan[64];

	for (int i = 0; i < 64; ++i)
		plan[i] = OK;
	plan[s.sends + 3u] = what; /* (the file's fourth record) */
	s.plan = plan;
	s.plan_n = 64;
	uint32_t at_file = p.offset, spent[2] = { 0, 0 };
	int fok = xi_net_file_send(path, "frame_1500_640x480.rgba", &p.offset,
				   piece, sizeof(piece), 0, &io, spent);
	uint32_t after_fail = l.expected, spent_end = p.offset;
	/*
	 * the next connection: lines first (the ring's), then the file again,
	 * whole
	 */
	connect_again(&l);
	for (int i = 0; i < 10; ++i)
		prog_line(&p, 80);
	ok = ok && prog_send(&p, &s, 0);
	int fok2 = xi_net_file_send(path, "frame_1500_640x480.rgba", &p.offset,
				    piece, sizeof(piece), 0, &io, NULL);
	for (int i = 0; i < 5; ++i)
		prog_line(&p, 80);
	ok = ok && prog_send(&p, &s, 0);
	/*
	 * what the listener kept: the first 30 lines, the file's first three
	 * records, 10 lines, the file whole, 5 lines
	 */
	char head[64];
	int hn = snprintf(head, sizeof(head),
			  "FILE frame_1500_640x480.rgba %u\n",
			  (unsigned int)content.n);
	struct Buf want = { 0 };
	size_t lines30 = 0;

	for (int i = 0, nl = 0; nl < 30; ++i) {
		lines30 = (size_t)i + 1u;
		nl += p.sent.p[i] == '\n';
	}
	buf_add(&want, p.sent.p, lines30);
	struct Buf whole = { 0 };

	buf_add(&whole, head, (size_t)hn);
	buf_add(&whole, content.p, content.n);
	buf_add(&want, whole.p, after_fail - lines30);
	size_t lines10 = 0;

	for (size_t i = lines30, nl = 0; nl < 10; ++i) {
		lines10 = i + 1u - lines30;
		nl += p.sent.p[i] == '\n';
	}
	buf_add(&want, p.sent.p + lines30, lines10);
	buf_add(&want, whole.p, whole.n);
	buf_add(&want, p.sent.p + lines30 + lines10,
		p.sent.n - lines30 - lines10);
	/*
	 * (its records: the FILE line, then 1024 + 476 bytes of the first
	 * 1500-byte piece, then the failed one, of 1024)
	 */
	uint32_t three = (uint32_t)hn + sizeof(piece);
	char text[240];

	snprintf(
		text, sizeof(text),
		"file, %s at its fourth record: the send reports it, the listener has the first three (and the fourth when delivered), the failed one's offset spent",
		name);
	check(!fok && at_file == lines30 &&
		      spent_end == at_file + three + XI_NET_REC_MAX &&
		      after_fail ==
			      lines30 + three +
				      (what == WHOLE ? XI_NET_REC_MAX : 0u),
	      text);
	snprintf(
		text, sizeof(text),
		"file, %s: the spent offsets named (%u..%u), the failed record's",
		name, (unsigned int)spent[0], (unsigned int)spent[1]);
	check(spent[0] == at_file + three && spent[1] == spent_end, text);
	snprintf(
		text, sizeof(text),
		"file, %s: the next connection's lines, then the file again whole, then more lines: every line once (gaps %u, repeated %u)",
		name, (unsigned int)l.gaps, (unsigned int)l.repeated);
	check(ok && fok2 && same(&l.got, &want) &&
		      l.gaps == (what == WHOLE ? 0u : 1u) && !l.repeated,
	      text);
	if (dir) {
		/*
		 * (for wii_net_ring_listener_test.py: the lines the
		 * listener should log, the file it should keep)
		 */
		char out[512];

		snprintf(out, sizeof(out), "%s/expect_lines.txt", dir);
		FILE *e = fopen(out, "wb");

		if (e) {
			fwrite(p.sent.p, 1, p.sent.n, e);
			fclose(e);
		}
		snprintf(out, sizeof(out), "%s/expect_file.bin", dir);
		e = fopen(out, "wb");
		if (e) {
			fwrite(content.p, 1, content.n, e);
			fclose(e);
		}
		snprintf(out, sizeof(out), "%s/expect_gaps.txt", dir);
		e = fopen(out, "wb");
		if (e) {
			fprintf(e, "%u\n", (unsigned int)l.gaps);
			fclose(e);
		}
	}
	buf_free(&content);
	buf_free(&want);
	buf_free(&whole);
	prog_free(&p);
	listener_free(&l);
	remove(path);
}

static void check_random(void)
{
	uint32_t failures = 0, bad_seeds = 0, connections = 0, lines = 0,
		 dropped = 0, long_splits = 0;
	for (uint32_t seed = 1; seed <= 300; ++seed) {
		uint32_t r = seed * 2654435761u | 1u;
		struct Prog p;
		struct Listener l = { 0 };
		uint32_t size = 1500u + rnd(&r) % 30000u;

		prog_init(&p, size);
		connect_again(&l);
		struct Sock s = {
			&l, 0, NULL, 0, seed * 7919u | 1u, 0, { 0 }, 0
		};
		for (int step = 0; step < 400; ++step) {
			uint32_t k = rnd(&r) % 8u;

			for (uint32_t i = 0; i < k; ++i)
				prog_line(&p, 12u + rnd(&r) % (size / 6u));
			if (rnd(&r) % 3u == 0u) {
				uint32_t sends = s.sends;
				/*
				 * (one call, a head read under the lock as the
				 * stream does, lines coming after it)
				 */
				struct XiNetRingIo io = { sock_send, sock_lock,
							  &s };
				uint32_t head = p.r.head;

				for (uint32_t i = 0, m = rnd(&r) % 3u; i < m;
				     ++i)
					prog_line(&p, 12u + rnd(&r) % 200u);
				if (!xi_net_ring_send(&p.r, head, &p.offset, 0,
						      &io))
					++failures, connect_again(&l);
				(void)sends;
			}
		}
		s.seed = 0; /* (the end: a connection that holds) */
		connect_again(&l);
		int ok = prog_send(&p, &s, 0);

		if (!ok || !same(&l.got, &p.sent) || l.gaps ||
		    l.expected != p.offset || s.locks || l.splits ||
		    s.midcuts) {
			if (++bad_seeds <= 3)
				printf("  seed %u: sent %zu, got %zu, gaps %u, lines cut at a reconnect %u, records cut in a line %u\n",
				       (unsigned int)seed, p.sent.n, l.got.n,
				       (unsigned int)l.gaps,
				       (unsigned int)l.splits,
				       (unsigned int)s.midcuts);
		}
		connections += l.connections, lines += p.line,
			dropped += p.dropped, long_splits += l.long_splits;
		prog_free(&p);
		listener_free(&l);
	}
	char text[240];

	snprintf(
		text, sizeof(text),
		"random: 300 runs (rings of 1.5-31 KB, %u lines, %u dropped for room, %u failed sends, %u connections): every line the ring took arrived once, in order, no gap, none cut in two at a reconnect but %u longer than a record",
		(unsigned int)lines, (unsigned int)dropped,
		(unsigned int)failures, (unsigned int)connections,
		(unsigned int)long_splits);
	check(bad_seeds == 0 && failures > 100, text);
}

/*
 * 100 lines of 80 bytes, the connection given up at the fourth record, the
 * next one sending on from it. A record that ended mid-line would cut a line
 * in two: the listener reads each connection's lines afresh, so it would lose
 * the head and log the tail as a line, with no gap counted. dir: the
 * connections written there
 */
static void check_midline(const char *dir)
{
	struct Prog p;
	struct Listener l = { 0 };

	l.dump_dir = dir;
	prog_init(&p, 64u << 10);
	connect_again(&l);
	for (int i = 0; i < 100; ++i)
		prog_line(&p, 80);
	int plan[] = { OK, OK, OK, FAIL };
	struct Sock s = { &l, 0, plan, 4, 0, 0, { 0 }, 0 };
	int ok = prog_send(&p, &s, 0);

	connect_again(&l);
	int ok2 = prog_send(&p, &s, 0);
	char text[240];

	snprintf(
		text, sizeof(text),
		"a reconnect after 3 records of 80-byte lines (%u bytes sent): every line once, none cut in two for the listener (splits %u, records cut in a line %u)",
		(unsigned int)(s.lens[0] + s.lens[1] + s.lens[2]),
		(unsigned int)l.splits, (unsigned int)s.midcuts);
	check(!ok && ok2 && same(&l.got, &p.sent) && !l.gaps && !l.splits &&
		      !s.midcuts,
	      text);
	if (dir) {
		char out[512];

		snprintf(out, sizeof(out), "%s/expect_lines.txt", dir);
		FILE *e = fopen(out, "wb");

		if (e) {
			fwrite(p.sent.p, 1, p.sent.n, e);
			fclose(e);
		}
		snprintf(out, sizeof(out), "%s/expect_gaps.txt", dir);
		e = fopen(out, "wb");
		if (e) {
			fprintf(e, "%u\n", (unsigned int)l.gaps);
			fclose(e);
		}
	}
	prog_free(&p);
	listener_free(&l);
}

/*
 * a file whose size ftell cannot give (-1): the "FILE <name> -1" line once,
 * and done, never that line for ever
 */
static void check_ftell(void)
{
	char path[] = "ringtest_ftell.bin";
	FILE *f = fopen(path, "wb");

	if (f) {
		fputs("twelve bytes", f);
		fclose(f);
	}
	struct Listener l = { 0 };

	connect_again(&l);
	int plan[64];

	for (int i = 0; i < 64; ++i)
		/* (a send that fails at last ends a loop that does not) */
		plan[i] = i < 50 ? OK : FAIL;
	struct Sock s = { &l, 0, plan, 64, 0, 0, { 0 }, 0 };
	struct XiNetRingIo io = { sock_send, sock_lock, &s };
	char piece[256];
	uint32_t offset = 0;

	g_ftell_fail = 1;
	int ok = xi_net_file_send(path, "x.bin", &offset, piece, sizeof(piece),
				  0, &io, NULL);
	s.sends = 0;
	uint32_t offset_old = offset; /* (the stream's offsets go on) */
	int ok_old = xi_net_file_send(path, "x.bin", &offset_old, piece,
				      sizeof(piece), 1, &io, NULL);
	g_ftell_fail = 0;
	static const char want[] = "FILE x.bin -1\nFILE x.bin -1\n";

	check(ok && ok_old && s.sends == 1 && l.got.n == sizeof(want) - 1 &&
		      !memcmp(l.got.p, want, sizeof(want) - 1),
	      "a file whose size ftell cannot give: its FILE line once and done (new and old ways)");
	listener_free(&l);
	remove(path);
}

/*
 * the file queue: a file whose send fails goes back to the front,
 * XI_NET_FILE_TRIES sends in all, then given up; the queue full, or the old
 * way: given up at once
 */
static void check_files_queue(void)
{
	struct XiNetFiles q;

	memset(&q, 0, sizeof(q));
	struct XiNetFile e = { 0 };

	xi_net_files_add(&q, "/a", "a b"), xi_net_files_add(&q, "/b", "b"),
		xi_net_files_add(&q, "/c", "c");
	int r1 = xi_net_files_take(&q, &e) && !strcmp(e.path, "/a") &&
		 !strcmp(e.name, "a_b") && e.tries == 0;
	int again1 = xi_net_files_failed(&q, &e, 0);
	int r2 = xi_net_files_take(&q, &e) && !strcmp(e.path, "/a") &&
		 e.tries == 1;
	int again2 = xi_net_files_failed(&q, &e, 0);
	int r3 = xi_net_files_take(&q, &e) && !strcmp(e.path, "/a") &&
		 e.tries == 2;
	int again3 = xi_net_files_failed(&q, &e, 0);
	int r4 = xi_net_files_take(&q, &e) && !strcmp(e.path, "/b") && q.n == 1;
	int old = xi_net_files_failed(&q, &e, 1);

	check(r1 && again1 && r2 && again2 && r3 && !again3 && r4 && !old &&
		      q.n == 1,
	      "the file queue: a failed file back at the front, sent 3 times in all, then given up; the old way gives up at once");
	memset(&q, 0, sizeof(q));
	uint32_t added = 0;

	for (int i = 0; i < 40; ++i)
		added += (uint32_t)xi_net_files_add(&q, "/f", "f");
	xi_net_files_take(&q, &e);
	xi_net_files_add(&q, "/g", "g");
	int full = xi_net_files_failed(&q, &e, 0);
	struct XiNetFiles none;

	memset(&none, 0, sizeof(none));
	check(added == XI_NET_FILES_MAX && !full && q.n == XI_NET_FILES_MAX &&
		      !xi_net_files_take(&none, &e),
	      "the file queue: 32 at most; a failed file with the queue full is given up; an empty queue gives none");
}

/*
 * the end of the exit's "log stream:" line: the files given up are named
 */
static void check_kept_text(void)
{
	char t[128];
	int none = !*xi_net_kept_text(t, sizeof(t), 0, 0, 0);

	xi_net_kept_text(t, sizeof(t), 0, 0, 2);
	int dropped = !strcmp(
		t,
		"; 0 KB kept for the next connection, 0 file(s) sent again, 2 file(s) given up");
	xi_net_kept_text(t, sizeof(t), 1500, 1, 0);
	int kept = !strcmp(
		t,
		"; 2 KB kept for the next connection, 1 file(s) sent again, 0 file(s) given up");
	check(none && dropped && kept,
	      "the exit line's end: nothing when all went, the files given up counted when any were");
}

int main(int argc, char **argv)
{
	const char *dump = NULL;

	for (int i = 1; i + 1 < argc; ++i)
		if (!strcmp(argv[i], "--dump"))
			dump = argv[i + 1];
	check_whole();
	check_partial(FAIL, "a send that fails (nothing taken)");
	check_partial(PART, "a send IOS took part of");
	check_partial(WHOLE, "a send IOS took whole but answered as failed");
	check_again(WHOLE, "a send IOS delivered whole but answered as failed");
	check_again(PART, "a send IOS took part of");
	check_wrap();
	check_old();
	check_lost();
	check_file(FAIL, "a send that fails", NULL);
	check_file(WHOLE, "a send IOS delivered whole but answered as failed",
		   NULL);
	char dir_file[256], dir_midline[256];

	if (dump) {
		snprintf(dir_file, sizeof(dir_file), "%s/file", dump);
		snprintf(dir_midline, sizeof(dir_midline), "%s/midline", dump);
		mkdir(dir_file, 0777);
		mkdir(dir_midline, 0777);
	}
	check_file(PART, "a send IOS took part of", dump ? dir_file : NULL);
	check_midline(dump ? dir_midline : NULL);
	check_random();
	check_ftell();
	check_files_queue();
	check_kept_text();
	printf("net-ring-test: %d passed, %d failed\n", g_passed, g_failed);
	return g_failed ? 1 : 0;
}
