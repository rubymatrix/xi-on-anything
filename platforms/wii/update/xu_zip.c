/*
 * A zip's central directory and its entries, unpacked (stored or deflate, zip64
 * sizes and offsets read). Each entry is checked against its CRC-32 and size.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "xu_internal.h"

struct XuZip {
	FILE *f;
	uint64_t size;
	uint8_t *cd;
	size_t cdn;
	int n;
	uint32_t *at; /* each entry's place in cd */
	uint32_t crc_t[256];
	uint8_t buf[65536];
};

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}
static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}
static uint64_t le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static int read_at(FILE *f, uint64_t at, void *p, size_t n)
{
	return fseeko(f, (off_t)at, SEEK_SET) == 0 && fread(p, 1, n, f) == n;
}

void xu_zip_close(struct XuZip *z)
{
	if (!z)
		return;
	if (z->f)
		fclose(z->f);
	free(z->cd);
	free(z->at);
	free(z);
}

struct XuZip *xu_zip_open(const char *path, char *err, size_t errn)
{
	struct XuZip *z = (struct XuZip *)calloc(1, sizeof(*z));

	if (z)
		z->f = fopen(path, "rb");
	if (!z || !z->f) {
		snprintf(err, errn, "cannot open %s", path);
		xu_zip_close(z);
		return NULL;
	}
	xu_crc32_table(z->crc_t);
	fseeko(z->f, 0, SEEK_END);
	z->size = (uint64_t)ftello(z->f);
	size_t tail = z->size < 65557 ? (size_t)z->size : 65557;
	/* 65536 bytes. The tail's first 21 are never an end record's start. */
	uint8_t *b = z->buf;
	uint64_t base = z->size - tail;

	if (tail > sizeof(z->buf)) {
		base += tail - sizeof(z->buf);
		tail = sizeof(z->buf);
	}
	if (tail < 22 || !read_at(z->f, base, b, tail))
		goto bad;
	long e = -1;

	for (long i = (long)tail - 22; i >= 0; --i)
		if (le32(b + i) == 0x06054b50) {
			e = i;
			break;
		}
	if (e < 0)
		goto bad;
	uint64_t count = le16(b + e + 10), cdsize = le32(b + e + 12),
		 cdoff = le32(b + e + 16);
	/*
	 * zip64: the locator just before the end record points at the zip64 end
	 * record.
	 */
	uint8_t l[56];

	if (base + (uint64_t)e >= 20 &&
	    read_at(z->f, base + (uint64_t)e - 20, l, 20) &&
	    le32(l) == 0x07064b50) {
		uint64_t at = le64(l + 8);

		if (!read_at(z->f, at, l, 56) || le32(l) != 0x06064b50)
			goto bad;
		count = le64(l + 32);
		cdsize = le64(l + 40);
		cdoff = le64(l + 48);
	}
	if (cdoff + cdsize > z->size || cdsize > (64u << 20) || count > 1000000)
		goto bad;
	z->cdn = (size_t)cdsize;
	z->cd = (uint8_t *)malloc(z->cdn + 1);
	z->at = (uint32_t *)malloc(((size_t)count + 1) * sizeof(*z->at));
	if (!z->cd || !z->at || !read_at(z->f, cdoff, z->cd, z->cdn))
		goto bad;
	size_t p = 0;

	for (uint64_t i = 0; i < count; ++i) {
		if (p + 46 > z->cdn || le32(z->cd + p) != 0x02014b50)
			goto bad;
		z->at[z->n++] = (uint32_t)p;
		p += 46u + le16(z->cd + p + 28) + le16(z->cd + p + 30) +
		     le16(z->cd + p + 32);
		if (p > z->cdn)
			goto bad;
	}
	return z;
bad:
	snprintf(err, errn, "%s is not a zip file (or a damaged one)", path);
	xu_zip_close(z);
	return NULL;
}

int xu_zip_count(const struct XuZip *z)
{
	return z->n;
}

int xu_zip_entry(struct XuZip *z, int i, struct XuZipEntry *e)
{
	memset(e, 0, sizeof(*e));
	if (i < 0 || i >= z->n)
		return -1;
	const uint8_t *c = z->cd + z->at[i];
	size_t nn = le16(c + 28), xn = le16(c + 30);

	e->flags = le16(c + 8);
	e->method = le16(c + 10);
	e->crc = le32(c + 16);
	e->csize = le32(c + 20);
	e->usize = le32(c + 24);
	e->offset = le32(c + 42);
	if (nn >= sizeof(e->name))
		return -1;
	memcpy(e->name, c + 46, nn);
	e->name[nn] = 0;
	e->dir = nn && (e->name[nn - 1] == '/' || e->name[nn - 1] == '\\');
	/*
	 * zip64's extra field: the sizes and offset that did not fit, in that
	 * order.
	 */
	for (const uint8_t *x = c + 46 + nn, *xe = x + xn; x + 4 <= xe;) {
		uint16_t id = le16(x), sz = le16(x + 2);
		const uint8_t *d = x + 4, *de = d + sz;

		if (de > xe)
			break;
		if (id == 1) {
			if (e->usize == 0xFFFFFFFFu && d + 8 <= de) {
				e->usize = le64(d);
				d += 8;
			}
			if (e->csize == 0xFFFFFFFFu && d + 8 <= de) {
				e->csize = le64(d);
				d += 8;
			}
			if (e->offset == 0xFFFFFFFFu && d + 8 <= de) {
				e->offset = le64(d);
				d += 8;
			}
		}
		x = de;
	}
	return 0;
}

struct Ex {
	struct XuZip *z;
	uint64_t at, left, got;
	uint32_t crc;
	XuOutFn out;
	void *user;
};

static int ex_in(void *u, uint8_t *buf, size_t cap)
{
	struct Ex *x = (struct Ex *)u;
	size_t n = x->left < cap ? (size_t)x->left : cap;

	if (!n)
		return 0;
	if (!read_at(x->z->f, x->at, buf, n))
		return -1;
	x->at += n;
	x->left -= n;
	return (int)n;
}

static int ex_out(void *u, const uint8_t *p, size_t n)
{
	struct Ex *x = (struct Ex *)u;

	x->crc = xu_crc32(x->z->crc_t, x->crc, p, n);
	x->got += n;
	return x->out(x->user, p, n);
}

int xu_zip_extract(struct XuZip *z, const struct XuZipEntry *e, XuOutFn out,
		   void *user, char *err, size_t errn)
{
	uint8_t h[30];

	if (e->flags & 1) {
		snprintf(err, errn, "%s: encrypted", e->name);
		return -1;
	}
	if (!read_at(z->f, e->offset, h, 30) || le32(h) != 0x04034b50) {
		snprintf(err, errn, "%s: no local header", e->name);
		return -1;
	}
	struct Ex x = { z,	  e->offset + 30 + le16(h + 26) + le16(h + 28),
			e->csize, 0,
			0,	  out,
			user };
	if (x.at + x.left > z->size) {
		snprintf(err, errn, "%s: past the zip's end", e->name);
		return -1;
	}
	int r;

	if (e->method == 0) {
		r = 0;
		while (x.left && !r) {
			int n = ex_in(&x, z->buf, sizeof(z->buf));

			r = n <= 0			  ? -1 :
			    ex_out(&x, z->buf, (size_t)n) ? -3 :
							    0;
		}
	} else if (e->method == 8)
		r = xu_inflate(ex_in, ex_out, &x);
	else {
		snprintf(err, errn, "%s: compression method %u not supported",
			 e->name, e->method);
		return -1;
	}
	if (r == -3)
		return -3;
	if (r || x.got != e->usize || x.crc != e->crc) {
		snprintf(err, errn, "%s: bad data (%s)", e->name,
			 r		   ? "deflate stream" :
			 x.got != e->usize ? "size" :
					     "CRC");
		return -1;
	}
	return 0;
}
