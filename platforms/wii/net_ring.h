/*
 * The log stream's ring and records (net_stream.c), kept apart from its
 * sockets so the host can test them: tests/wii_net_ring_test.c
 * (tools/build_wii.py net-ring-test).
 *
 * Lines wait in a ring of `size` bytes, [tail, head) modulo size. The stream's
 * thread sends them as records: "\x02R<offset> <length> <crc32>\n" in hex
 * (8, 4 and 8 digits), then at most XI_NET_REC_MAX bytes. The offset counts
 * the stream's bytes from the run's start, across connections.
 * tools/wii_net_run.py keeps a record when its checksum holds and its offset
 * is the next one it wants.
 *
 * The tail moves past a record only once it was sent whole. A failed send
 * leaves the unsent records in the ring for the next connection, at the
 * offsets they had. FFXI_WII_STREAMOLD=1 instead drops the rest of the
 * stretch being sent (xi_net_ring_send's `old`).
 *
 * A record ends at a line's end; only a line longer than a record is cut. The
 * listener starts each connection's lines afresh, so a record ending inside a
 * line would split that line at a reconnect.
 *
 * A record IOS took but never delivered is still lost. The listener sees it as
 * a gap. Sending it again would need acknowledgements from the listener.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Smaller than the stretches a console's IOS sends twice. */
#define XI_NET_REC_MAX 1024u
/* "\x02R" offset(8) ' ' length(4) ' ' crc(8) '\n' */
#define XI_NET_REC_HEAD 25u
/* tests/wii_net_ring_test.c overrides this to make it fail. */
#ifndef XI_NET_FTELL
#define XI_NET_FTELL(f) ftell(f)
#endif

struct XiNetRing {
	char *buf;
	uint32_t size; /* holds size - 1 bytes at most */
	/*
	 * [tail, head) wait to be sent. Producers move head under the
	 * stream's lock. Only the stream's thread moves tail, also under the
	 * lock, and producers read it to find the room.
	 */
	uint32_t head, tail;
	/* Length of a failed record at the tail, to send again; 0: none */
	uint32_t again;
};

static inline uint32_t xi_net_ring_used(const struct XiNetRing *r)
{
	return (r->head - r->tail + r->size) % r->size;
}

/*
 * Puts one line and its newline in the ring, with a space first when pad.
 * Returns 0 when there is no room. The caller holds the stream's lock.
 */
static inline int xi_net_ring_put(struct XiNetRing *r, const char *text,
				  size_t n, int pad)
{
	uint32_t need = (uint32_t)n + 1u + (uint32_t)(pad != 0);

	if (xi_net_ring_used(r) + need >= r->size)
		return 0;
	if (pad) {
		r->buf[r->head] = ' ';
		r->head = (r->head + 1u) % r->size;
	}
	for (size_t i = 0; i < n; ++i) {
		r->buf[r->head] = text[i];
		r->head = (r->head + 1u) % r->size;
	}
	r->buf[r->head] = '\n';
	r->head = (r->head + 1u) % r->size;
	return 1;
}

static inline uint32_t xi_net_crc32(const uint8_t *p, uint32_t n)
{
	static uint32_t table[256];

	if (!table[1])
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t c = i;

			for (int k = 0; k < 8; ++k)
				c = c & 1u ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	uint32_t c = 0xFFFFFFFFu;

	for (uint32_t i = 0; i < n; ++i)
		c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

/*
 * Writes a record of len bytes (1 to XI_NET_REC_MAX) into rec, which holds
 * XI_NET_REC_HEAD + len bytes. Returns the record's size.
 */
static inline uint32_t xi_net_record(uint8_t *rec, uint32_t offset,
				     const void *p, uint32_t len)
{
	char head[32];

	snprintf(head, sizeof(head), "\x02R%08x %04x %08x\n",
		 (unsigned int)offset, (unsigned int)len,
		 (unsigned int)xi_net_crc32((const uint8_t *)p, len));
	memcpy(rec, head, XI_NET_REC_HEAD);
	memcpy(rec + XI_NET_REC_HEAD, p, len);
	return XI_NET_REC_HEAD + len;
}

/*
 * send returns 1 when the record went whole, 0 when the connection broke or
 * stalled. lock takes (on) or drops the stream's lock around tail moves.
 */
struct XiNetRingIo {
	int (*send)(void *ctx, const uint8_t *rec, uint32_t n);
	void (*lock)(void *ctx, int on);
	void *ctx;
};

/*
 * Sends the ring from its tail up to head (read by the caller under the lock)
 * as records, moving *offset on by each one sent. Returns 1 when all went, 0
 * at a failed send.
 *
 * old = 0: a record leaves the ring only once sent whole, so the failed one
 * and those after it stay for the next connection.
 *
 * old = 1 (FFXI_WII_STREAMOLD=1): sends one stretch, to head or the ring's
 * end, and moves the tail past it whatever was sent. The rest is dropped and
 * the offset does not count it.
 */
static inline int xi_net_ring_send(struct XiNetRing *r, uint32_t head,
				   uint32_t *offset, int old,
				   const struct XiNetRingIo *io)
{
	static uint8_t rec[XI_NET_REC_HEAD + XI_NET_REC_MAX];
	uint32_t tail = r->tail; /* (the stream's thread alone moves it) */

	if (old) {
		uint32_t end = head > tail ? head : r->size;
		int ok = 1;

		for (uint32_t at = tail; ok && at < end;) {
			uint32_t len = end - at > XI_NET_REC_MAX ?
					       XI_NET_REC_MAX :
					       end - at;
			ok = io->send(io->ctx, rec,
				      xi_net_record(rec, *offset, r->buf + at,
						    len));
			if (ok) {
				*offset += len;
				at += len;
			}
		}
		io->lock(io->ctx, 1);
		r->tail = end % r->size;
		io->lock(io->ctx, 0);
		return ok;
	}
	static char line[XI_NET_REC_MAX];

	while (tail != head) {
		uint32_t left = (head - tail + r->size) % r->size;
		uint32_t len = left > XI_NET_REC_MAX ? XI_NET_REC_MAX : left;
		/*
		 * A failed record goes again exactly as it was, not grown by
		 * newer lines. IOS may have delivered it, and the listener
		 * drops a record at an offset it already has.
		 */
		if (r->again && r->again < len)
			len = r->again;
		/* Gather across the ring's end. */
		uint32_t first = r->size - tail < len ? r->size - tail : len;

		memcpy(line, r->buf + tail, first);
		memcpy(line + first, r->buf, len - first);
		if (!r->again) {
			uint32_t cut = len;

			while (cut && line[cut - 1] != '\n')
				--cut;
			/* No newline: a line longer than a record is cut. */
			if (cut)
				len = cut;
		}
		if (!io->send(io->ctx, rec,
			      xi_net_record(rec, *offset, line, len))) {
			r->again = len;
			return 0;
		}
		r->again = 0;
		*offset += len;
		tail = (tail + len) % r->size;
		io->lock(io->ctx, 1);
		r->tail = tail;
		io->lock(io->ctx, 0);
	}
	return 1;
}

/*
 * Sends a file as records: a "FILE <name> <size>\n" line, then the file read
 * piece_n bytes at a time into piece. Returns 1 when all went or the file
 * cannot be opened, 0 at a failed send. The caller sends a failed file again
 * whole on the next connection.
 *
 * Unless old, a failed record's offsets are spent: IOS may have delivered it,
 * and the listener would drop the next record at that offset. When spent is
 * not NULL it gets those offsets, [spent[0], spent[1]), so the harness can
 * tell that gap from lost lines.
 *
 * When ftell fails, only the "FILE <name> -1" line is sent.
 */
static inline int xi_net_file_send(const char *path, const char *name,
				   uint32_t *offset, char *piece,
				   uint32_t piece_n, int old,
				   const struct XiNetRingIo *io,
				   uint32_t *spent)
{
	static uint8_t rec[XI_NET_REC_HEAD + XI_NET_REC_MAX];
	FILE *f = fopen(path, "rb");

	if (!f)
		return 1;
	fseek(f, 0, SEEK_END);
	long size = XI_NET_FTELL(f);

	fseek(f, 0, SEEK_SET);
	char head[160];
	uint32_t hn = (uint32_t)snprintf(head, sizeof(head), "FILE %s %ld\n",
					 name, size);
	int ok = 1;

	/* left = -1: the FILE line first. */
	for (long left = -1; ok && left;) {
		const char *p = head;
		uint32_t n = hn;

		if (left >= 0) {
			n = left > (long)piece_n ? piece_n : (uint32_t)left;
			size_t got = fread(piece, 1, n, f);

			/* The size is promised: pad what could not be read. */
			if (got < n)
				memset(piece + got, 0, n - got);
			p = piece;
		}
		for (uint32_t k = 0; ok && k < n;) {
			uint32_t len = n - k > XI_NET_REC_MAX ? XI_NET_REC_MAX :
								n - k;
			ok = io->send(io->ctx, rec,
				      xi_net_record(rec, *offset, p + k, len));
			if (!ok && !old && spent) {
				spent[0] = *offset;
				spent[1] = *offset + len;
			}
			if (ok || !old) {
				*offset += len;
				k += len;
			}
		}
		left = left < 0 ? (size > 0 ? size : 0) : left - (long)n;
	}
	fclose(f);
	return ok;
}

/*
 * Files waiting to be sent, in order. A failed file goes back to the front for
 * the next connection, up to XI_NET_FILE_TRIES sends, then it is given up.
 * FFXI_WII_STREAMOLD=1 gives it up at once.
 */
#define XI_NET_FILES_MAX 32u
#define XI_NET_FILE_TRIES 3u

struct XiNetFile {
	char path[128], name[64];
	uint32_t tries; /* failed sends so far */
};

struct XiNetFiles {
	struct XiNetFile f[XI_NET_FILES_MAX];
	uint32_t n;
};

/*
 * Adds a file at the queue's end. Spaces in its name become '_', because the
 * FILE line is split at spaces. Returns 0 when full.
 */
static inline int xi_net_files_add(struct XiNetFiles *q, const char *path,
				   const char *name)
{
	if (q->n >= XI_NET_FILES_MAX)
		return 0;
	struct XiNetFile *e = &q->f[q->n++];

	snprintf(e->path, sizeof(e->path), "%s", path);
	snprintf(e->name, sizeof(e->name), "%s", name);
	e->tries = 0;
	for (char *c = e->name; *c; ++c)
		if (*c == ' ')
			*c = '_';
	return 1;
}

/* Takes the queue's first file into *out. Returns 0 when empty. */
static inline int xi_net_files_take(struct XiNetFiles *q, struct XiNetFile *out)
{
	if (!q->n)
		return 0;
	*out = q->f[0];
	memmove(&q->f[0], &q->f[1], (q->n - 1u) * sizeof(q->f[0]));
	--q->n;
	return 1;
}

/*
 * Puts a failed file back at the queue's front (1), or gives it up (0): its
 * tries are spent, the queue is full, or old is set.
 */
static inline int xi_net_files_failed(struct XiNetFiles *q,
				      const struct XiNetFile *e, int old)
{
	if (old || e->tries + 1u >= XI_NET_FILE_TRIES ||
	    q->n >= XI_NET_FILES_MAX)
		return 0;
	memmove(&q->f[1], &q->f[0], q->n * sizeof(q->f[0]));
	q->f[0] = *e;
	++q->f[0].tries;
	++q->n;
	return 1;
}

/*
 * The tail of app_wii.c's "log stream: ..." exit line: what failed connections
 * left for the next one and the files given up. "" when none.
 */
static inline const char *xi_net_kept_text(char *text, size_t n,
					   uint32_t bytes_kept,
					   uint32_t files_resent,
					   uint32_t files_dropped)
{
	text[0] = 0;
	if (bytes_kept || files_resent || files_dropped)
		snprintf(
			text, n,
			"; %u KB kept for the next connection, %u file(s) sent again, %u file(s) given up",
			(unsigned int)((bytes_kept + 1023u) >> 10),
			(unsigned int)files_resent,
			(unsigned int)files_dropped);
	return text;
}
