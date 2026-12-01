/*
 * A small BitTorrent client for one file, download only. Peers come from the
 * trackers (xu_net.c), the info dictionary from the peers when it is not on the
 * card yet (BEP 9 over BEP 10), then the pieces (BEP 3's wire protocol). Each
 * piece is checked against its SHA-1 and written whole at its place in
 * <name>.part.
 *
 * <name>.state keeps the verified pieces: a header and a bit field whose bits
 * are only ever set, written after the data is flushed. <name>.info keeps the
 * info dictionary. A cut download goes on from there, after checking its pieces
 * again.
 *
 * At most max_peers sockets, one piece buffer per downloading peer (8 MB in all
 * at most) and 40 KB of receive buffer per peer, all from the heap.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#if defined(__wii__)
#include "net_wii.h"
#endif

#include "xu_internal.h"

/*
 * IOS has no signals and refuses flags it does not know. libogc defines
 * MSG_NOSIGNAL, but every send with it failed on the console.
 */
#if defined(__wii__)
#undef MSG_NOSIGNAL
#endif
#if !defined(MSG_NOSIGNAL)
#define MSG_NOSIGNAL 0
#endif

#define BLOCK 16384u
#define PIPE 8 /* requests in flight per peer */
#define RXCAP (40u * 1024u)
#define TXCAP 1024u
#define META_MAX (1u << 20) /* the info dictionary's largest size */
#define BUF_BUDGET (8u << 20) /* all piece buffers together */
#define MAX_KNOWN 300
#define MAX_PEERS 16
/* Our ut_metadata number: the peer sends with it (BEP 10). */
#define OUR_META_ID 3

struct Peer {
	int s;
	struct XuPeerAddr a;
	int state; /* 0 connecting, 1 handshake sent, 2 talking */
	uint64_t since, last_rx, last_tx, last_piece;
	int choked, interested, ext, meta_id, sent_ext;
	uint32_t meta_size;
	uint8_t *hv; /* the pieces it has */
	uint32_t hvn;
	uint8_t *rx;
	uint32_t rxn;
	uint8_t tx[TXCAP];
	uint32_t txn;
	int piece; /* -1 none */
	uint8_t *buf;
	uint32_t next, got, plen;
	int inflight, strikes;
	uint8_t blk[512]; /* the piece's 16 KB blocks received */
	int meta_piece; /* the metadata piece asked for, -1 none */
	uint64_t meta_at;
};

struct Known {
	struct XuPeerAddr a;
	uint8_t fails, busy;
};

struct Bt {
	const struct XuBtCtx *c;
	struct XuAnnounce ann;
	struct Peer p[MAX_PEERS];
	int np, max;
	struct Known *known;
	int nknown, next_known;
	/* the info dictionary */
	uint8_t *meta;
	uint32_t meta_size;
	uint8_t meta_have[64]; /* its 16 KB pieces, up to 1 MB */
	struct XuInfo info;
	int have_info;
	/* the file */
	int fd, sfd;
	uint8_t *done; /* bit field */
	uint8_t *active; /* peers on each piece */
	uint32_t ndone;
	uint64_t done_bytes;
	int bufs, dirty;
	uint64_t saved_at;
	char part[512], state[512], infof[512], final[480];
	/* rate */
	uint64_t rate_at[8], rate_bytes[8];
	uint64_t total_rx;
	char *err;
	size_t errn;
};

static void logf_(struct Bt *b, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void logf_(struct Bt *b, const char *fmt, ...)
{
	if (!b->c->log)
		return;
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	b->c->log(b->c->user, line);
}

static int bit(const uint8_t *f, uint32_t i)
{
	return (f[i >> 3] >> (7 - (i & 7))) & 1;
}
static void set_bit(uint8_t *f, uint32_t i)
{
	f[i >> 3] |= (uint8_t)(0x80 >> (i & 7));
}

int xu_state_count(const uint8_t *bits, uint32_t npieces)
{
	int n = 0;

	for (uint32_t i = 0; i < npieces; ++i)
		n += bit(bits, i);
	return n;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}
static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t piece_size(const struct Bt *b, uint32_t i)
{
	uint64_t at = (uint64_t)i * b->info.piece_len;
	uint64_t left = b->info.length - at;

	return left < b->info.piece_len ? (uint32_t)left : b->info.piece_len;
}

/* --- files --- */
static int write_at(int fd, uint64_t at, const void *p, size_t n)
{
	if (lseek(fd, (off_t)at, SEEK_SET) != (off_t)at)
		return -1;
	for (size_t done = 0; done < n;) {
		long k = (long)write(fd, (const char *)p + done, n - done);

		if (k <= 0)
			return -1;
		done += (size_t)k;
	}
	return 0;
}

static int read_at(int fd, uint64_t at, void *p, size_t n)
{
	if (lseek(fd, (off_t)at, SEEK_SET) != (off_t)at)
		return -1;
	for (size_t done = 0; done < n;) {
		long k = (long)read(fd, (char *)p + done, n - done);

		if (k <= 0)
			return -1;
		done += (size_t)k;
	}
	return 0;
}

/* "XUS1", hash, length (8), piece length, pieces, 4 spare */
#define STATE_HDR 44

static void state_save(struct Bt *b, int force)
{
	if (!b->dirty || b->sfd < 0 ||
	    (!force && xu_now_ms() - b->saved_at < 2000))
		return;
	fsync(b->fd); /* data on the card before the bits that say so */
	write_at(b->sfd, STATE_HDR, b->done, (b->info.npieces + 7) / 8);
	fsync(b->sfd);
	b->dirty = 0;
	b->saved_at = xu_now_ms();
}

static int verify_piece(struct Bt *b, uint32_t i, uint8_t *buf)
{
	uint8_t h[20];
	uint32_t n = piece_size(b, i);

	if (read_at(b->fd, (uint64_t)i * b->info.piece_len, buf, n))
		return 0;
	xu_sha1(buf, n, h);
	return !memcmp(h, b->info.hashes + 20 * (size_t)i, 20);
}

static void progress(struct Bt *b, enum XuPhase ph, uint64_t done,
		     uint64_t total);

/*
 * Opens the .part and .state files for the known info: resumed when they match,
 * made when not. 0 or -1.
 */
static int storage_open(struct Bt *b)
{
	uint32_t nb = (b->info.npieces + 7) / 8;

	b->done = (uint8_t *)calloc(1, nb + 1);
	b->active = (uint8_t *)calloc(1, b->info.npieces + 1);
	if (!b->done || !b->active)
		return snprintf(b->err, b->errn, "out of memory"), -1;
	uint8_t hdr[STATE_HDR];

	memset(hdr, 0, sizeof(hdr));
	memcpy(hdr, "XUS1", 4);
	memcpy(hdr + 4, b->c->magnet->hash, 20);
	wr32(hdr + 24, (uint32_t)(b->info.length >> 32));
	wr32(hdr + 28, (uint32_t)b->info.length);
	wr32(hdr + 32, b->info.piece_len);
	wr32(hdr + 36, b->info.npieces);
	int resumed = 0;

	b->fd = open(b->part, O_RDWR);
	b->sfd = b->fd >= 0 ? open(b->state, O_RDWR) : -1;
	if (b->sfd >= 0) {
		uint8_t was[STATE_HDR];
		struct stat st;

		if (!read_at(b->sfd, 0, was, sizeof(was)) &&
		    !memcmp(was, hdr, sizeof(hdr)) &&
		    !read_at(b->sfd, STATE_HDR, b->done, nb) &&
		    !fstat(b->fd, &st) &&
		    (uint64_t)st.st_size >= b->info.length)
			resumed = 1;
		else
			memset(b->done, 0, nb);
	}
	if (!resumed) {
		if (b->fd >= 0)
			close(b->fd);
		if (b->sfd >= 0)
			close(b->sfd);
		b->fd = open(b->part, O_RDWR | O_CREAT | O_TRUNC, 0644);
		b->sfd = open(b->state, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (b->fd < 0 || b->sfd < 0)
			return snprintf(b->err, b->errn, "cannot write in %s",
					b->c->work_dir),
			       -1;
		/*
		 * Take the whole file's room now. The pieces are written in
		 * place later.
		 */
		struct stat st;

		if (ftruncate(b->fd, (off_t)b->info.length) ||
		    fstat(b->fd, &st) ||
		    (uint64_t)st.st_size < b->info.length) {
			uint8_t *z = (uint8_t *)calloc(1, 256 * 1024);
			uint64_t at = 0;

			for (; z && at < b->info.length; at += 256 * 1024) {
				uint64_t n = b->info.length - at < 256 * 1024 ?
						     b->info.length - at :
						     256 * 1024;
				if (write_at(b->fd, at, z, (size_t)n))
					break;
			}
			free(z);
			if (at < b->info.length)
				return snprintf(b->err, b->errn,
						"cannot make %s (card full?)",
						b->part),
				       -1;
		}
		if (write_at(b->sfd, 0, hdr, sizeof(hdr)) ||
		    write_at(b->sfd, STATE_HDR, b->done, nb))
			return snprintf(b->err, b->errn, "cannot write %s",
					b->state),
			       -1;
		fsync(b->fd);
		fsync(b->sfd);
		return 0;
	}
	/*
	 * Resumed: check the pieces it says it has again, in case the card lost
	 * a write.
	 */
	uint8_t *buf = (uint8_t *)malloc(b->info.piece_len);

	if (!buf)
		return snprintf(b->err, b->errn, "out of memory"), -1;
	uint32_t had = 0, bad = 0;

	for (uint32_t i = 0; i < b->info.npieces; ++i) {
		if (xu_cancelled(b->c->cancel))
			break;
		if (!bit(b->done, i))
			continue;
		++had;
		if (verify_piece(b, i, buf)) {
			b->ndone++;
			b->done_bytes += piece_size(b, i);
		} else {
			b->done[i >> 3] &= (uint8_t)~(0x80 >> (i & 7));
			++bad;
		}
		progress(b, XU_VERIFY, (uint64_t)i * b->info.piece_len,
			 b->info.length);
	}
	free(buf);
	if (bad) {
		b->dirty = 1;
		state_save(b, 1);
	}
	logf_(b,
	      "[update] resumed %s: %u of %u pieces kept (%u failed their check)",
	      b->info.name, had - bad, b->info.npieces, bad);
	return 0;
}

/* The info dictionary is known: check it, parse it and keep it on the card. */
static int info_take(struct Bt *b, uint8_t *d, uint32_t n, int save)
{
	uint8_t h[20];

	xu_sha1(d, n, h);
	if (memcmp(h, b->c->magnet->hash, 20))
		return 0;
	char err[160];

	if (!xu_info_parse((const char *)d, n, &b->info, err, sizeof(err))) {
		snprintf(b->err, b->errn, "%s", err);
		return -1;
	}
	if (b->c->magnet->length && b->c->magnet->length != b->info.length) {
		snprintf(b->err, b->errn,
			 "the torrent's length is not the magnet's");
		return -1;
	}
	if ((b->info.piece_len + BLOCK - 1) / BLOCK > 8 * sizeof(b->p[0].blk)) {
		snprintf(b->err, b->errn, "pieces of %u bytes: too large",
			 b->info.piece_len);
		return -1;
	}
	if (b->meta != d)
		free(b->meta);
	b->meta = d;
	b->meta_size = n;
	b->have_info = 1;
	if (save) {
		FILE *f = fopen(b->infof, "wb");

		if (f) {
			fwrite(d, 1, n, f);
			fclose(f);
		}
	}
	logf_(b, "[update] %s: %llu bytes, %u pieces of %u KB", b->info.name,
	      (unsigned long long)b->info.length, b->info.npieces,
	      b->info.piece_len / 1024);
	return 1;
}

/* --- peers --- */
static void queue(struct Peer *p, const void *d, uint32_t n)
{
	if (n && p->txn + n <= TXCAP) {
		memcpy(p->tx + p->txn, d, n);
		p->txn += n;
	}
}

static void msg(struct Peer *p, uint8_t id, const void *payload, uint32_t n)
{
	uint8_t h[5];

	wr32(h, n + 1);
	h[4] = id;
	if (p->txn + 5 + n > TXCAP)
		return;
	queue(p, h, 5);
	queue(p, payload, n);
}

static void flush_tx(struct Peer *p)
{
	if (!p->txn || p->s < 0)
		return;
	long k = (long)send(p->s, (const char *)p->tx, p->txn, MSG_NOSIGNAL);

	if (k > 0) {
		memmove(p->tx, p->tx + k, p->txn - (uint32_t)k);
		p->txn -= (uint32_t)k;
		p->last_tx = xu_now_ms();
	} else if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
		p->state = -1; /* gone */
}

static void drop_piece(struct Bt *b, struct Peer *p)
{
	if (p->piece >= 0 && b->active && b->active[p->piece])
		b->active[p->piece]--;
	p->piece = -1;
	p->inflight = 0;
	p->got = 0;
	p->next = 0;
}

static void peer_close(struct Bt *b, struct Peer *p, int fail)
{
	drop_piece(b, p);
	if (p->s >= 0)
		close(p->s);
	for (int i = 0; i < b->nknown; ++i)
		if (b->known[i].a.ip == p->a.ip &&
		    b->known[i].a.port == p->a.port) {
			b->known[i].busy = 0;
			if (fail && b->known[i].fails < 255)
				b->known[i].fails++;
		}
	if (p->buf)
		b->bufs--;
	free(p->buf);
	free(p->hv);
	free(p->rx);
	*p = b->p[--b->np];
	memset(&b->p[b->np], 0, sizeof(b->p[b->np]));
}

static int peer_has(const struct Peer *p, uint32_t i)
{
	return p->hv && (i >> 3) < p->hvn && bit(p->hv, i);
}

static void have_grow(struct Peer *p, uint32_t bytes)
{
	if (bytes <= p->hvn || bytes > (1u << 20))
		return;
	uint8_t *n = (uint8_t *)realloc(p->hv, bytes);

	if (!n)
		return;
	memset(n + p->hvn, 0, bytes - p->hvn);
	p->hv = n;
	p->hvn = bytes;
}

static void send_ext_handshake(struct Peer *p)
{
	static const char d[] = "d1:md11:ut_metadatai3ee1:v14:xi-on-anythinge";
	uint8_t m[sizeof(d)];

	m[0] = 0;
	memcpy(m + 1, d, sizeof(d) - 1);
	msg(p, 20, m, sizeof(d));
	p->sent_ext = 1;
}

static void want_meta(struct Bt *b, struct Peer *p)
{
	if (b->have_info || !p->meta_id || !b->meta_size || p->meta_piece >= 0)
		return;
	uint32_t n = (b->meta_size + BLOCK - 1) / BLOCK;
	uint64_t now = xu_now_ms();

	for (uint32_t i = 0; i < n; ++i) {
		if (bit(b->meta_have, i))
			continue;
		int taken = 0; /* asked of another peer in the last 20 s */

		for (int k = 0; k < b->np; ++k)
			taken |= &b->p[k] != p &&
				 b->p[k].meta_piece == (int)i &&
				 now - b->p[k].meta_at < 20000;
		if (taken && i + 1 < n)
			continue;
		char d[64];
		int dn = snprintf(d + 1, sizeof(d) - 1,
				  "d8:msg_typei0e5:piecei%uee", i);
		d[0] = (char)p->meta_id;
		msg(p, 20, d, (uint32_t)dn + 1);
		p->meta_piece = (int)i;
		p->meta_at = now;
		return;
	}
}

static void on_ext(struct Bt *b, struct Peer *p, const uint8_t *m, uint32_t n)
{
	if (!n)
		return;
	const char *d = (const char *)m + 1;
	const char *end = (const char *)m + n;

	if (m[0] == 0) {
		int64_t v;
		const char *mm = xu_ben_get(d, end, "m", NULL);

		if (mm &&
		    xu_ben_int(xu_ben_get(mm, end, "ut_metadata", NULL), end,
			       &v) &&
		    v > 0 && v < 256)
			p->meta_id = (int)v;
		if (xu_ben_int(xu_ben_get(d, end, "metadata_size", NULL), end,
			       &v) &&
		    v > 0 && v <= (int64_t)META_MAX) {
			p->meta_size = (uint32_t)v;
			if (!b->have_info && !b->meta_size) {
				b->meta = (uint8_t *)malloc((size_t)v);
				if (b->meta) {
					b->meta_size = (uint32_t)v;
					memset(b->meta_have, 0,
					       sizeof(b->meta_have));
				}
			}
		}
		return;
	}
	if (m[0] != OUR_META_ID || b->have_info)
		return;
	const char *de = xu_ben_skip(d, end, 0);
	int64_t type, piece, total;

	if (!de ||
	    !xu_ben_int(xu_ben_get(d, de, "msg_type", NULL), de, &type) ||
	    !xu_ben_int(xu_ben_get(d, de, "piece", NULL), de, &piece))
		return;
	if (p->meta_piece == piece)
		p->meta_piece = -1;
	if (type != 1)
		return; /* a reject: another peer, another time */
	uint32_t np = (b->meta_size + BLOCK - 1) / BLOCK;

	if (!xu_ben_int(xu_ben_get(d, de, "total_size", NULL), de, &total) ||
	    (uint32_t)total != b->meta_size || piece < 0 ||
	    (uint32_t)piece >= np)
		return;
	uint32_t at = (uint32_t)piece * BLOCK, len = (uint32_t)(end - de);
	uint32_t want = b->meta_size - at < BLOCK ? b->meta_size - at : BLOCK;

	if (len != want)
		return;
	memcpy(b->meta + at, de, len);
	set_bit(b->meta_have, (uint32_t)piece);
	for (uint32_t i = 0; i < np; ++i)
		if (!bit(b->meta_have, i))
			return;
	int r = info_take(b, b->meta, b->meta_size, 1);

	if (r == 0) {
		logf_(b,
		      "[update] the info dictionary from the peers did not match the info hash; asking again");
		memset(b->meta_have, 0, sizeof(b->meta_have));
	}
}

static int pick_piece(struct Bt *b, struct Peer *p, int pi)
{
	uint32_t n = b->info.npieces,
		 start = (uint32_t)pi * n / (uint32_t)(b->max ? b->max : 1);
	int best = -1, best_active = 3;

	for (uint32_t k = 0; k < n; ++k) {
		uint32_t i = (start + k) % n;

		if (bit(b->done, i) || !peer_has(p, i) ||
		    b->active[i] >= best_active)
			continue;
		best = (int)i;
		best_active = b->active[i];
		if (!best_active)
			break;
	}
	return best;
}

static void fill_requests(struct Bt *b, struct Peer *p, int pi)
{
	if (!b->have_info || b->fd < 0 || p->state != 2)
		return;
	if (!p->interested) {
		msg(p, 2, NULL, 0);
		p->interested = 1;
	}
	if (p->choked)
		return;
	if (p->piece < 0) {
		if (!p->buf) {
			uint32_t cap = BUF_BUDGET / b->info.piece_len;

			if ((uint32_t)b->bufs >= (cap ? cap : 1))
				return;
			p->buf = (uint8_t *)malloc(b->info.piece_len);
			if (!p->buf)
				return;
			b->bufs++;
		}
		int i = pick_piece(b, p, pi);

		if (i < 0)
			return;
		p->piece = i;
		p->plen = piece_size(b, (uint32_t)i);
		p->next = 0;
		p->got = 0;
		p->inflight = 0;
		memset(p->blk, 0, sizeof(p->blk));
		b->active[i]++;
		p->last_piece = xu_now_ms();
	}
	while (p->inflight < PIPE && p->next < p->plen &&
	       p->txn + 17 <= TXCAP) {
		uint8_t r[12];
		uint32_t len = p->plen - p->next < BLOCK ? p->plen - p->next :
							   BLOCK;
		wr32(r, (uint32_t)p->piece);
		wr32(r + 4, p->next);
		wr32(r + 8, len);
		msg(p, 6, r, 12);
		p->next += len;
		p->inflight++;
	}
}

static void on_block(struct Bt *b, struct Peer *p, const uint8_t *m, uint32_t n)
{
	if (n < 8 || !b->have_info)
		return;
	uint32_t i = rd32(m), begin = rd32(m + 4), len = n - 8;

	if ((int)i != p->piece || begin % BLOCK || begin + len > p->plen ||
	    !len)
		return;
	p->last_piece = xu_now_ms();
	if (p->inflight)
		p->inflight--;
	if (bit(b->done, i)) {
		drop_piece(b, p); /* another peer finished it (end game) */
		return;
	}
	uint32_t k = begin / BLOCK;

	if (bit(p->blk, k))
		return;
	set_bit(p->blk, k);
	memcpy(p->buf + begin, m + 8, len);
	p->got += len;
	b->total_rx += len;
	if (p->got < p->plen)
		return;
	uint8_t h[20];

	xu_sha1(p->buf, p->plen, h);
	if (memcmp(h, b->info.hashes + 20 * (size_t)i, 20)) {
		logf_(b, "[update] piece %u from %u.%u.%u.%u failed its check",
		      i, p->a.ip >> 24, (p->a.ip >> 16) & 255,
		      (p->a.ip >> 8) & 255, p->a.ip & 255);
		p->strikes++;
		drop_piece(b, p);
		if (p->strikes >= 3)
			p->state = -1;
		return;
	}
	if (write_at(b->fd, (uint64_t)i * b->info.piece_len, p->buf, p->plen)) {
		/* The error stops the loop. */
		snprintf(b->err, b->errn,
			 "cannot write %s (card full or removed?)", b->part);
		return;
	}
	set_bit(b->done, i);
	b->ndone++;
	b->done_bytes += p->plen;
	b->dirty = 1;
	drop_piece(b, p);
}

/* One whole message: len bytes from m, the id and its payload. */
static void on_msg(struct Bt *b, struct Peer *p, const uint8_t *m, uint32_t len)
{
	if (!len)
		return; /* keep-alive */
	uint8_t id = m[0];
	const uint8_t *d = m + 1;
	uint32_t n = len - 1;

	switch (id) {
	case 0:
		p->choked = 1;
		drop_piece(b, p); /* its requests are void */
		break;
	case 1:
		p->choked = 0;
		break;
	case 4:
		if (n >= 4) {
			uint32_t i = rd32(d);

			have_grow(p, i / 8 + 1);
			if (i / 8 < p->hvn)
				set_bit(p->hv, i);
		}
		break;
	case 5:
		have_grow(p, n);
		if (n <= p->hvn)
			memcpy(p->hv, d, n);
		break;
	case 7:
		on_block(b, p, d, n);
		break;
	case 20:
		on_ext(b, p, d, n);
		break;
	default:
		break; /* requests (we give nothing), cancels, ports */
	}
}

static void on_readable(struct Bt *b, struct Peer *p)
{
	for (int round = 0; round < 4; ++round) {
		long k = (long)recv(p->s, (char *)p->rx + p->rxn,
				    RXCAP - p->rxn, 0);
		if (k == 0 ||
		    (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
			p->state = -1;
			return;
		}
		if (k < 0)
			return;
		p->rxn += (uint32_t)k;
		p->last_rx = xu_now_ms();
		uint32_t at = 0;

		if (p->state == 1) {
			if (p->rxn < 68)
				continue;
			if (p->rx[0] != 19 ||
			    memcmp(p->rx + 1, "BitTorrent protocol", 19) ||
			    memcmp(p->rx + 28, b->ann.hash, 20)) {
				p->state = -1;
				return;
			}
			p->ext = (p->rx[25] & 0x10) != 0;
			p->state = 2;
			at = 68;
			if (p->ext)
				send_ext_handshake(p);
		}
		while (p->state == 2 && p->rxn - at >= 4) {
			uint32_t len = rd32(p->rx + at);

			if (len > RXCAP - 4) {
				p->state = -1;
				return;
			}
			if (p->rxn - at - 4 < len)
				break;
			on_msg(b, p, p->rx + at + 4, len);
			at += 4 + len;
			if (p->state < 0 || b->err[0])
				break;
		}
		if (at) {
			memmove(p->rx, p->rx + at, p->rxn - at);
			p->rxn -= at;
		}
		if ((uint32_t)k < 4096 || p->state < 0)
			return;
	}
}

static void connect_more(struct Bt *b)
{
	uint64_t now = xu_now_ms();

	for (int tries = 0; b->np < b->max && tries < b->nknown; ++tries) {
		struct Known *k = &b->known[b->next_known++ % b->nknown];

		if (k->busy || k->fails >= 3)
			continue;
		int s = xu_tcp_connect(k->a.ip, k->a.port);

		if (s < 0) {
			k->fails++;
			continue;
		}
		struct Peer *p = &b->p[b->np];

		memset(p, 0, sizeof(*p));
		p->rx = (uint8_t *)malloc(RXCAP);
		if (!p->rx) {
			close(s);
			return;
		}
		p->s = s;
		p->a = k->a;
		p->since = now;
		p->last_rx = now;
		p->choked = 1;
		p->piece = -1;
		p->meta_piece = -1;
		k->busy = 1;
		b->np++;
	}
}

static void handshake(struct Bt *b, struct Peer *p)
{
	uint8_t h[68];

	h[0] = 19;
	memcpy(h + 1, "BitTorrent protocol", 19);
	memset(h + 20, 0, 8);
	h[25] = 0x10; /* the extension protocol (BEP 10) */
	memcpy(h + 28, b->ann.hash, 20);
	memcpy(h + 48, b->ann.peer_id, 20);
	queue(p, h, 68);
	p->state = 1;
	p->since = xu_now_ms();
}

static uint32_t rate(struct Bt *b)
{
	uint64_t now = xu_now_ms();
	int slot = (int)((now / 1000) % 8);

	if (b->rate_at[slot] != now / 1000) {
		b->rate_at[slot] = now / 1000;
		b->rate_bytes[slot] = b->total_rx;
	}
	/* The bytes since the oldest mark of the last few seconds. */
	uint64_t oldest = now / 1000, bytes = b->total_rx;

	for (int i = 0; i < 8; ++i) {
		if (b->rate_at[i] && now / 1000 - b->rate_at[i] <= 5 &&
		    b->rate_at[i] < oldest) {
			oldest = b->rate_at[i];
			bytes = b->rate_bytes[i];
		}
	}
	uint64_t secs = now / 1000 - oldest;

	return secs ? (uint32_t)((b->total_rx - bytes) / secs) : 0;
}

static void progress(struct Bt *b, enum XuPhase ph, uint64_t done,
		     uint64_t total)
{
	static uint64_t last; /* one download at a time */
	uint64_t now = xu_now_ms();

	if (!b->c->progress || (now - last < 250 && done < total))
		return;
	last = now;
	int talking = 0;

	for (int i = 0; i < b->np; ++i)
		talking += b->p[i].state == 2;
	b->c->progress(b->c->user, ph, done, total, rate(b), talking,
		       b->nknown);
}

static void announce(struct Bt *b)
{
	if (b->c->fixed_peers) {
		for (int i = 0; i < b->c->nfixed && b->nknown < MAX_KNOWN;
		     ++i) {
			int was = b->nknown;
			struct XuPeerAddr t[1];

			if (xu_add_peer(t, 0, 1, b->c->fixed_peers[i].ip,
					b->c->fixed_peers[i].port)) {
				int dup = 0;

				for (int k = 0; k < was; ++k)
					dup |= b->known[k].a.ip == t[0].ip &&
					       b->known[k].a.port == t[0].port;
				if (!dup) {
					b->known[b->nknown].a = t[0];
					b->known[b->nknown].fails = 0;
					b->nknown++;
				}
			}
		}
		for (int k = 0; k < b->nknown; ++k)
			if (b->known[k].fails >= 3)
				b->known[k].fails = 1;
		return;
	}
	progress(b, XU_TRACKERS, 0, 0);
	struct XuPeerAddr *t =
		(struct XuPeerAddr *)malloc(MAX_KNOWN * sizeof(*t));

	if (!t)
		return;
	int n = 0;

	for (int k = 0; k < b->nknown; ++k)
		t[n++] = b->known[k].a;
	b->ann.left = b->have_info ?
			      b->info.length - b->done_bytes :
			      (b->c->magnet->length ? b->c->magnet->length : 1);
	b->ann.downloaded = b->done_bytes;
	int got = xu_trackers(b->c->magnet, &b->ann, t, n, MAX_KNOWN, n + 60,
			      12000, b->c->cancel, b->c->log, b->c->user);
	for (int k = b->nknown; k < got; ++k) {
		b->known[k].a = t[k];
		b->known[k].fails = 0;
		b->known[k].busy = 0;
	}
	logf_(b, "[update] peers: %d new, %d known", got - b->nknown, got);
	b->nknown = got;
	free(t);
	/* Peers that failed before get another chance. */
	for (int k = 0; k < b->nknown; ++k)
		if (b->known[k].fails >= 3)
			b->known[k].fails = 1;
}

int xu_bt_fetch(const struct XuBtCtx *c, char *out_path, size_t outn, char *err,
		size_t errn)
{
	struct Bt *b = (struct Bt *)calloc(1, sizeof(*b));

	if (!b)
		return snprintf(err, errn, "out of memory"), -1;
	int r = -1;

	b->c = c;
	b->err = err;
	b->errn = errn;
	b->fd = -1;
	b->sfd = -1;
	err[0] = 0;
	b->max = c->max_peers > 0 && c->max_peers <= MAX_PEERS ? c->max_peers :
								 8;
	snprintf(b->final, sizeof(b->final), "%s/%s", c->work_dir,
		 c->magnet->name);
	snprintf(b->part, sizeof(b->part), "%s.part", b->final);
	snprintf(b->state, sizeof(b->state), "%s.state", b->final);
	snprintf(b->infof, sizeof(b->infof), "%s.info", b->final);
	snprintf(out_path, outn, "%s", b->final);
	memcpy(b->ann.hash, c->magnet->hash, 20);
	memcpy(b->ann.peer_id, "-XA0100-", 8);
	uint64_t seed = xu_now_ms() * 6364136223846793005ull ^ (uintptr_t)b;

	for (int i = 8; i < 20; ++i) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		b->ann.peer_id[i] = (uint8_t)('a' + (seed >> 59) % 26);
	}
	b->ann.port = 6881;
	b->known = (struct Known *)calloc(MAX_KNOWN, sizeof(*b->known));
	if (!b->known) {
		snprintf(err, errn, "out of memory");
		goto out;
	}
	/* The info dictionary from an earlier run. */
	{
		FILE *f = fopen(b->infof, "rb");

		if (f) {
			fseek(f, 0, SEEK_END);
			long n = ftell(f);

			fseek(f, 0, SEEK_SET);
			uint8_t *d = n > 0 && n <= (long)META_MAX ?
					     (uint8_t *)malloc((size_t)n) :
					     NULL;
			if (d && fread(d, 1, (size_t)n, f) == (size_t)n &&
			    info_take(b, d, (uint32_t)n, 0) == 1)
				logf_(b, "[update] info dictionary from %s",
				      b->infof);
			else {
				/* A stale one: ask the peers again. */
				free(d);
				err[0] = 0;
			}
			fclose(f);
		}
	}
	struct stat st;

	if (b->have_info && !stat(b->final, &st) &&
	    (uint64_t)st.st_size == b->info.length) {
		logf_(b, "[update] %s: already downloaded", c->magnet->name);
		r = 0;
		goto out;
	}
	if (b->have_info && storage_open(b))
		goto out;
	uint64_t last_announce = 0, last_peer = xu_now_ms();
	int announces = 0;
	struct pollfd pf[MAX_PEERS];

	while (!b->have_info || b->ndone < b->info.npieces) {
		if (xu_cancelled(c->cancel)) {
			r = -2;
			goto out;
		}
		if (err[0])
			goto out;
		if (c->stop_after && (int)b->ndone >= c->stop_after) {
			r = -2;
			goto out;
		}
		uint64_t now = xu_now_ms();
		int open_known = 0;

		for (int k = 0; k < b->nknown; ++k)
			open_known += !b->known[k].busy &&
				      b->known[k].fails < 3;
		if (!open_known && b->np < b->max &&
		    (!announces ||
		     now - last_announce >
			     (uint64_t)(announces < 3 ? 15000 : 60000))) {
			announce(b);
			last_announce = xu_now_ms();
			announces++;
			if (xu_cancelled(c->cancel))
				continue;
		}
		if (b->np)
			last_peer = now;
		else if (now - last_peer > 10 * 60 * 1000) {
			snprintf(
				err, errn,
				"no peers for 10 minutes (no one is sharing %s?)",
				c->magnet->name);
			goto out;
		}
		connect_more(b);
		/* The info is now known: open the files. */
		if (b->have_info && b->fd == -1) {
			if (storage_open(b))
				goto out;
			continue;
		}
		for (int i = 0; i < b->np; ++i) {
			struct Peer *p = &b->p[i];

			if (p->state == 2) {
				want_meta(b, p);
				fill_requests(b, p, i);
				if (now - p->last_tx > 90000)
					queue(p, "\0\0\0\0", 4);
			}
			pf[i].fd = p->s;
			pf[i].events =
				(short)(p->state == 0 ?
						POLLOUT :
						POLLIN |
							(p->txn ? POLLOUT : 0));
			pf[i].revents = 0;
		}
		unsigned int np = b->np > 0 && b->np <= MAX_PEERS ?
					  (unsigned int)b->np :
					  0;
		if (!np) {
			xu_sleep_ms(200);
			continue;
		}
		int pr = poll(pf, (nfds_t)np, 100);

		now = xu_now_ms();
		for (int i = (int)np - 1; i >= 0; --i) {
			struct Peer *p = &b->p[i];
			short re = pr > 0 ? pf[i].revents : 0;

			if (p->state == 0) {
				if (re & (POLLERR | POLLHUP | POLLNVAL))
					p->state = -1;
				else if (re & POLLOUT) {
					int k = xu_tcp_connected(p->s, p->a.ip,
								 p->a.port);
					if (k > 0)
						handshake(b, p);
					else if (k < 0)
						p->state = -1;
				} else if (now - p->since > 10000)
					p->state = -1;
			}
			if (p->state > 0 && (re & POLLOUT))
				flush_tx(p);
			if (p->state > 0 && (re & (POLLIN | POLLHUP | POLLERR)))
				on_readable(b, p);
			if (p->state > 0 && p->txn)
				flush_tx(p);
			if (p->state == 1 && now - p->since > 15000)
				p->state = -1;
			/*
			 * A peer that sends nothing while asked gives its place
			 * to another.
			 */
			if (p->state == 2 && p->piece >= 0 && p->inflight &&
			    now - p->last_piece > 30000)
				p->state = -1;
			if (p->state == 2 && now - p->last_rx > 120000)
				p->state = -1;
			if (p->state == 2 && b->have_info && p->choked &&
			    now - p->since > 60000 && open_known)
				p->state = -1;
			if (p->state == 2 && p->meta_piece >= 0 &&
			    now - p->meta_at > 20000)
				p->meta_piece = -1;
			if (p->state < 0)
				peer_close(b, p, p->last_rx == p->since);
		}
		if (b->have_info) {
			state_save(b, 0);
			progress(b, XU_DOWNLOAD, b->done_bytes, b->info.length);
		} else
			progress(b, XU_METADATA, 0, b->c->magnet->length);
	}
	state_save(b, 1);
	close(b->fd);
	b->fd = -1;
	close(b->sfd);
	b->sfd = -1;
	remove(b->final);
	if (rename(b->part, b->final)) {
		snprintf(err, errn, "cannot rename %s", b->part);
		goto out;
	}
	remove(b->state);
	progress(b, XU_DOWNLOAD, b->info.length, b->info.length);
	logf_(b, "[update] %s: downloaded and checked (%u pieces)",
	      c->magnet->name, b->info.npieces);
	r = 0;
out:
	if (b->fd >= 0) {
		state_save(b, 1);
		close(b->fd);
	}
	if (b->sfd >= 0)
		close(b->sfd);
	while (b->np)
		peer_close(b, &b->p[b->np - 1], 0);
	free(b->meta);
	free(b->done);
	free(b->active);
	free(b->known);
	free(b);
	if (r == -1 && !err[0])
		snprintf(err, errn, "download failed");
	return r;
}
