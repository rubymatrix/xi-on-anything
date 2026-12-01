/*
 * Raw deflate (RFC 1951), streamed. Input comes through a callback, output
 * through a 128 KB ring: the 32 KB window plus room to hand out 64 KB at a
 * time, so the card gets large writes. Huffman codes of up to 9 bits decode
 * through a table, longer ones bit by bit with puff's canonical walk. All state
 * is on the heap.
 */
#include <stdlib.h>
#include <string.h>

#include "xu_internal.h"

#define FAST 9
#define RING (1u << 17)
#define HALF (RING / 2)

struct Huff {
	uint16_t count[16];
	uint16_t sym[288];
	/* length << 9 | symbol. 0: the code is longer than FAST. */
	uint16_t fast[1 << FAST];
};

struct XuInflate {
	XuInFn in;
	XuOutFn out;
	void *user;
	uint32_t bits;
	int nbits, fake; /* fake: zero bytes fed past the input's end */
	size_t ipos, ilen;
	int ieof;
	uint32_t wpos, flushed; /* bytes produced and handed out, mod 2^32 */
	int stopped;
	struct Huff lit, dist;
	uint8_t ibuf[16384];
	uint8_t win[RING];
};

static int byte_in(struct XuInflate *s)
{
	if (s->ipos == s->ilen) {
		if (!s->ieof) {
			int n = s->in(s->user, s->ibuf, sizeof(s->ibuf));

			if (n > 0) {
				s->ipos = 0;
				s->ilen = (size_t)n;
			} else
				s->ieof = 1;
		}
		if (s->ipos == s->ilen)
			return ++s->fake, 0;
	}
	return s->ibuf[s->ipos++];
}

static inline void need(struct XuInflate *s, int n)
{
	while (s->nbits < n) {
		s->bits |= (uint32_t)byte_in(s) << s->nbits;
		s->nbits += 8;
	}
}

static inline uint32_t getbits(struct XuInflate *s, int n)
{
	if (!n)
		return 0;
	need(s, n);
	uint32_t v = s->bits & ((1u << n) - 1);

	s->bits >>= n;
	s->nbits -= n;
	return v;
}

static int build(struct Huff *h, const uint8_t *len, int n)
{
	uint16_t offs[16];

	memset(h->count, 0, sizeof(h->count));
	memset(h->fast, 0, sizeof(h->fast));
	for (int i = 0; i < n; ++i)
		h->count[len[i]]++;
	/* No codes. Only allowed for distances, and an error if one is used. */
	if (h->count[0] == n)
		return 0;
	int left = 1;

	for (int l = 1; l < 16; ++l) {
		left <<= 1;
		left -= h->count[l];
		if (left < 0)
			return -1; /* over-subscribed */
	}
	offs[1] = 0;
	for (int l = 1; l < 15; ++l)
		offs[l + 1] = (uint16_t)(offs[l] + h->count[l]);
	for (int i = 0; i < n; ++i)
		if (len[i])
			h->sym[offs[len[i]]++] = (uint16_t)i;
	/*
	 * The fast table holds the canonical codes in order, each bit-reversed,
	 * because deflate sends codes from their top bit.
	 */
	uint32_t code = 0;
	int k = 0;

	for (int l = 1; l <= FAST; ++l) {
		for (int c = 0; c < h->count[l]; ++c, ++code, ++k) {
			uint32_t r = 0;

			for (int b = 0; b < l; ++b)
				r |= ((code >> b) & 1) << (l - 1 - b);
			for (uint32_t x = r; x < (1u << FAST); x += 1u << l)
				h->fast[x] = (uint16_t)(l << 9 | h->sym[k]);
		}
		code <<= 1;
	}
	return 0;
}

static int decode(struct XuInflate *s, const struct Huff *h)
{
	need(s, FAST);
	uint16_t f = h->fast[s->bits & ((1u << FAST) - 1)];

	if (f) {
		int l = f >> 9;

		s->bits >>= l;
		s->nbits -= l;
		return f & 511;
	}
	/* Longer codes: the canonical walk, a bit at a time. */
	int code = 0, first = 0, index = 0;

	for (int l = 1; l < 16; ++l) {
		code |= (int)getbits(s, 1);
		int c = h->count[l];

		if (code - c < first)
			return h->sym[index + (code - first)];
		index += c;
		first += c;
		first <<= 1;
		code <<= 1;
	}
	return -1;
}

static int flush(struct XuInflate *s, int all)
{
	while (s->wpos - s->flushed >= HALF || (all && s->wpos != s->flushed)) {
		uint32_t at = s->flushed % RING, n = s->wpos - s->flushed;

		if (n > HALF)
			n = HALF;
		if (n > RING - at)
			n = RING - at;
		if (s->out(s->user, s->win + at, n))
			return s->stopped = 1, -1;
		s->flushed += n;
	}
	return 0;
}

static inline int put(struct XuInflate *s, int c)
{
	s->win[s->wpos++ % RING] = (uint8_t)c;
	return s->wpos - s->flushed >= HALF ? flush(s, 0) : 0;
}

static const uint16_t lbase[29] = { 3,	4,  5,	6,   7,	  8,   9,   10,	 11, 13,
				    15, 17, 19, 23,  27,  31,  35,  43,	 51, 59,
				    67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t lextra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
				    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dbase[30] = { 1,	  2,	3,    4,     5,	    7,
				    9,	  13,	17,   25,    33,    49,
				    65,	  97,	129,  193,   257,   385,
				    513,  769,	1025, 1537,  2049,  3073,
				    4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t dextra[30] = { 0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
				    4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
				    9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(struct XuInflate *s)
{
	for (;;) {
		int sym = decode(s, &s->lit);

		if (sym < 0 || s->fake > 4)
			return s->fake > 4 ? -2 : -1;
		if (sym < 256) {
			if (put(s, sym))
				return -3;
			continue;
		}
		if (sym == 256)
			return 0;
		sym -= 257;
		if (sym >= 29)
			return -1;
		uint32_t len = lbase[sym] + getbits(s, lextra[sym]);
		int d = decode(s, &s->dist);

		if (d < 0 || d >= 30)
			return -1;
		uint32_t dist = dbase[d] + getbits(s, dextra[d]);

		if (dist > s->wpos)
			return -1; /* before the stream's start */
		while (len--)
			if (put(s, s->win[(s->wpos - dist) % RING]))
				return -3;
	}
}

static int fixed(struct XuInflate *s)
{
	uint8_t l[288];
	int i = 0;

	for (; i < 144; ++i)
		l[i] = 8;
	for (; i < 256; ++i)
		l[i] = 9;
	for (; i < 280; ++i)
		l[i] = 7;
	for (; i < 288; ++i)
		l[i] = 8;
	build(&s->lit, l, 288);
	for (i = 0; i < 30; ++i)
		l[i] = 5;
	build(&s->dist, l, 30);
	return codes(s);
}

static int dynamic(struct XuInflate *s)
{
	static const uint8_t order[19] = { 16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
					   11, 4,  12, 3, 13, 2, 14, 1, 15 };
	uint8_t len[320];
	int nlen = (int)getbits(s, 5) + 257, ndist = (int)getbits(s, 5) + 1,
	    ncode = (int)getbits(s, 4) + 4;
	if (nlen > 286 || ndist > 30)
		return -1;
	memset(len, 0, sizeof(len));
	for (int i = 0; i < ncode; ++i)
		len[order[i]] = (uint8_t)getbits(s, 3);
	if (build(&s->lit, len, 19))
		return -1;
	for (int i = 0; i < nlen + ndist;) {
		int sym = decode(s, &s->lit);

		if (sym < 0 || s->fake > 4)
			return s->fake > 4 ? -2 : -1;
		if (sym < 16) {
			len[i++] = (uint8_t)sym;
			continue;
		}
		int rep, v = 0;

		if (sym == 16) {
			if (!i)
				return -1;
			v = len[i - 1];
			rep = 3 + (int)getbits(s, 2);
		} else if (sym == 17)
			rep = 3 + (int)getbits(s, 3);
		else
			rep = 11 + (int)getbits(s, 7);
		if (i + rep > nlen + ndist)
			return -1;
		while (rep--)
			len[i++] = (uint8_t)v;
	}
	if (!len[256])
		return -1;
	if (build(&s->lit, len, nlen) || build(&s->dist, len + nlen, ndist))
		return -1;
	return codes(s);
}

static int stored(struct XuInflate *s)
{
	/*
	 * Align to the byte. Whole bytes the decoder looked ahead at stay in
	 * the bit buffer.
	 */
	int drop = s->nbits & 7;

	s->bits >>= drop;
	s->nbits -= drop;
	uint32_t n = getbits(s, 16), nn = getbits(s, 16);

	if ((n ^ 0xFFFF) != nn)
		return -1;
	while (n--) {
		int c = s->nbits ? (int)getbits(s, 8) : byte_in(s);

		if (s->fake > 4 || (s->fake && !s->nbits))
			return -2;
		if (put(s, c))
			return -3;
	}
	return 0;
}

int xu_inflate(XuInFn in, XuOutFn out, void *user)
{
	struct XuInflate *s = (struct XuInflate *)calloc(1, sizeof(*s));

	if (!s)
		return -1;
	s->in = in;
	s->out = out;
	s->user = user;
	int last, r = 0;

	do {
		last = (int)getbits(s, 1);
		int type = (int)getbits(s, 2);

		r = type == 0 ? stored(s) :
		    type == 1 ? fixed(s) :
		    type == 2 ? dynamic(s) :
				-1;
		/* the block used bytes the input did not have */
		if (!r && s->fake > 0 && s->nbits < 8 * s->fake)
			r = -2;
	} while (!r && !last);
	if (!r && flush(s, 1))
		r = -3;
	if (s->stopped)
		r = -3;
	free(s);
	return r;
}
