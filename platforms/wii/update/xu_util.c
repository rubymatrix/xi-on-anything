/*
 * The updater's small parts: SHA-1, CRC-32, bencode, magnet links and URLs, the
 * torrent's info dictionary, the launcher API's JSON, versions, and where a zip
 * path lands in the game folder.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xu_internal.h"

/* --- SHA-1 (FIPS 180-4) --- */
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void sha1_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

	for (int i = 0; i < 16; ++i)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 0; i < 80; ++i) {
		uint32_t f, k;

		if (i >= 16)
			w[i & 15] = ROL(w[(i + 13) & 15] ^ w[(i + 8) & 15] ^
						w[(i + 2) & 15] ^ w[i & 15],
					1);
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		uint32_t t = ROL(a, 5) + f + e + k + w[i & 15];

		e = d;
		d = c;
		c = ROL(b, 30);
		b = a;
		a = t;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

void xu_sha1_init(struct XuSha1 *s)
{
	static const uint32_t h0[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE,
					0x10325476, 0xC3D2E1F0 };
	memcpy(s->h, h0, sizeof(h0));
	s->n = 0;
}

void xu_sha1_update(struct XuSha1 *s, const void *data, size_t n)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t have = (size_t)(s->n & 63);

	s->n += n;
	if (have) {
		size_t k = 64 - have < n ? 64 - have : n;

		memcpy(s->buf + have, p, k);
		p += k;
		n -= k;
		have += k;
		if (have < 64)
			return;
		sha1_block(s->h, s->buf);
	}
	for (; n >= 64; p += 64, n -= 64)
		sha1_block(s->h, p);
	memcpy(s->buf, p, n);
}

void xu_sha1_final(struct XuSha1 *s, uint8_t out[20])
{
	uint64_t bits = s->n * 8;
	uint8_t pad[72] = { 0x80 };
	size_t have = (size_t)(s->n & 63),
	       k = have < 56 ? 56 - have : 120 - have;
	for (int i = 0; i < 8; ++i)
		pad[k + i] = (uint8_t)(bits >> (56 - 8 * i));
	xu_sha1_update(s, pad, k + 8);
	for (int i = 0; i < 20; ++i)
		out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

void xu_sha1(const void *p, size_t n, uint8_t out[20])
{
	struct XuSha1 s;

	xu_sha1_init(&s);
	xu_sha1_update(&s, p, n);
	xu_sha1_final(&s, out);
}

/* --- CRC-32 --- */
void xu_crc32_table(uint32_t t[256])
{
	for (uint32_t i = 0; i < 256; ++i) {
		uint32_t c = i;

		for (int k = 0; k < 8; ++k)
			c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		t[i] = c;
	}
}

uint32_t xu_crc32(const uint32_t t[256], uint32_t crc, const void *data,
		  size_t n)
{
	const uint8_t *p = (const uint8_t *)data;

	crc = ~crc;
	while (n--)
		crc = t[(crc ^ *p++) & 255] ^ (crc >> 8);
	return ~crc;
}

/* --- bencode --- */
static const char *ben_len(const char *p, const char *end, size_t *n)
{
	size_t v = 0;

	if (p >= end || !isdigit((unsigned char)*p))
		return NULL;
	for (; p < end && isdigit((unsigned char)*p); ++p) {
		if (v > (size_t)1 << 28)
			return NULL;
		v = v * 10 + (size_t)(*p - '0');
	}
	if (p >= end || *p != ':' || (size_t)(end - p - 1) < v)
		return NULL;
	*n = v;
	return p + 1;
}

const char *xu_ben_skip(const char *p, const char *end, int depth)
{
	if (!p || p >= end || depth > 32)
		return NULL;
	if (*p == 'i') {
		const char *q = memchr(p, 'e', (size_t)(end - p));

		return q ? q + 1 : NULL;
	}
	if (*p == 'l' || *p == 'd') {
		for (++p; p && p < end && *p != 'e';)
			p = xu_ben_skip(p, end, depth + 1);
		return p && p < end ? p + 1 : NULL;
	}
	size_t n;
	const char *s = ben_len(p, end, &n);

	return s ? s + n : NULL;
}

const char *xu_ben_get(const char *p, const char *end, const char *key,
		       const char **vend)
{
	if (!p || p >= end || *p != 'd')
		return NULL;
	size_t kn = strlen(key);

	for (++p; p < end && *p != 'e';) {
		size_t n;
		const char *k = ben_len(p, end, &n);

		if (!k)
			return NULL;
		const char *v = k + n;
		const char *ve = xu_ben_skip(v, end, 1);

		if (!ve)
			return NULL;
		if (n == kn && !memcmp(k, key, n)) {
			if (vend)
				*vend = ve;
			return v;
		}
		p = ve;
	}
	return NULL;
}

int xu_ben_int(const char *p, const char *end, int64_t *out)
{
	if (!p || p >= end || *p != 'i')
		return 0;
	int neg = 0;
	int64_t v = 0;
	++p;
	if (p < end && *p == '-') {
		neg = 1;
		++p;
	}
	if (p >= end || !isdigit((unsigned char)*p))
		return 0;
	for (; p < end && isdigit((unsigned char)*p); ++p)
		v = v * 10 + (*p - '0');
	if (p >= end || *p != 'e')
		return 0;
	*out = neg ? -v : v;
	return 1;
}

const char *xu_ben_str(const char *p, const char *end, size_t *n)
{
	return p ? ben_len(p, end, n) : NULL;
}

/* --- URLs and magnets --- */
static int hexv(int c)
{
	return c >= '0' && c <= '9' ? c - '0' :
	       c >= 'a' && c <= 'f' ? c - 'a' + 10 :
	       c >= 'A' && c <= 'F' ? c - 'A' + 10 :
				      -1;
}

size_t xu_url_decode(const char *s, size_t n, char *out, size_t cap)
{
	size_t o = 0;

	for (size_t i = 0; i < n && o + 1 < cap; ++i) {
		if (s[i] == '%' && i + 2 < n + 0 && hexv(s[i + 1]) >= 0 &&
		    hexv(s[i + 2]) >= 0)
			out[o++] = (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])),
			i += 2;
		else if (s[i] == '+')
			out[o++] = ' ';
		else
			out[o++] = s[i];
	}
	out[o] = 0;
	return o;
}

int xu_url_parse(const char *url, struct XuUrl *u)
{
	memset(u, 0, sizeof(*u));
	const char *p;

	if (!strncmp(url, "http://", 7)) {
		u->scheme = 0;
		u->port = 80;
		p = url + 7;
	} else if (!strncmp(url, "https://", 8)) {
		u->scheme = 1;
		u->port = 443;
		p = url + 8;
	} else if (!strncmp(url, "udp://", 6)) {
		u->scheme = 2;
		u->port = 0;
		p = url + 6;
	} else
		return 0;
	size_t hn = strcspn(p, ":/?");

	if (!hn || hn >= sizeof(u->host))
		return 0;
	memcpy(u->host, p, hn);
	p += hn;
	if (*p == ':') {
		char *e;
		long v = strtol(p + 1, &e, 10);

		if (v <= 0 || v > 65535)
			return 0;
		u->port = (uint16_t)v;
		p = e;
	}
	if (!u->port)
		return 0;
	if (*p == '/' || *p == '?') {
		if (strlen(p) + 2 > sizeof(u->path))
			return 0;
		snprintf(u->path, sizeof(u->path), "%s%s", *p == '?' ? "/" : "",
			 p);
	} else if (!*p)
		strcpy(u->path, "/");
	else
		return 0;
	return 1;
}

static int base32v(int c)
{
	c = toupper(c);
	return c >= 'A' && c <= 'Z' ? c - 'A' :
	       c >= '2' && c <= '7' ? c - '2' + 26 :
				      -1;
}

/* A 40-digit hex info hash. 0 if a digit is bad. */
static int hash_hex(const char *v, uint8_t *hash)
{
	int ok = 1;

	for (int i = 0; i < 20; ++i) {
		int a = hexv(v[2 * i]), b = hexv(v[2 * i + 1]);

		if (a < 0 || b < 0)
			ok = 0;
		hash[i] = (uint8_t)(a * 16 + b);
	}
	return ok;
}

/* A 32-letter base32 info hash. 0 if a letter is bad. */
static int hash_base32(const char *v, uint8_t *hash)
{
	uint64_t acc = 0;
	int bits = 0, o = 0, ok = 1;

	for (int i = 0; i < 32; ++i) {
		int c = base32v(v[i]);

		if (c < 0)
			ok = 0;
		acc = acc << 5 | (uint64_t)(c & 31);
		bits += 5;
		if (bits >= 8) {
			hash[o++] = (uint8_t)(acc >> (bits - 8));
			bits -= 8;
		}
	}
	return ok;
}

void xu_magnet_free(struct XuMagnet *m)
{
	for (int i = 0; i < m->ntr; ++i)
		free(m->tr[i]);
	m->ntr = 0;
}

int xu_magnet_parse(const char *uri, struct XuMagnet *m, char *err, size_t errn)
{
	memset(m, 0, sizeof(*m));
	if (strncmp(uri, "magnet:?", 8)) {
		snprintf(err, errn, "not a magnet link");
		return 0;
	}
	int have_hash = 0;

	for (const char *p = uri + 8; *p;) {
		size_t n = strcspn(p, "&");
		const char *eq = memchr(p, '=', n);

		if (eq) {
			size_t kn = (size_t)(eq - p), vn = n - kn - 1;
			const char *v = eq + 1;

			if (kn == 2 && !memcmp(p, "xt", 2) && vn > 9 &&
			    !strncmp(v, "urn:btih:", 9)) {
				v += 9;
				vn -= 9;
				if (vn == 40)
					have_hash = hash_hex(v, m->hash);
				else if (vn == 32)
					have_hash = hash_base32(v, m->hash);
			} else if (kn == 2 && !memcmp(p, "dn", 2))
				xu_url_decode(v, vn, m->name, sizeof(m->name));
			else if (kn == 2 && !memcmp(p, "xl", 2))
				m->length = strtoull(v, NULL, 10);
			else if (kn == 2 && !memcmp(p, "tr", 2) &&
				 m->ntr < XU_MAX_TRACKERS) {
				char *t = (char *)malloc(vn + 1);

				if (t) {
					xu_url_decode(v, vn, t, vn + 1);
					int dup = 0;

					for (int i = 0; i < m->ntr; ++i)
						dup |= !strcmp(m->tr[i], t);
					if (dup)
						free(t);
					else
						m->tr[m->ntr++] = t;
				}
			}
		}
		p += n;
		if (*p == '&')
			++p;
	}
	if (!have_hash) {
		snprintf(err, errn,
			 "the magnet link has no BitTorrent info hash");
		xu_magnet_free(m);
		return 0;
	}
	/*
	 * Only a plain file name is safe, because it names the download in the
	 * work folder.
	 */
	if (!m->name[0] || strchr(m->name, '/') || strchr(m->name, '\\') ||
	    !strcmp(m->name, "..") || m->name[0] == '.') {
		static const char hx[] = "0123456789abcdef";

		for (int i = 0; i < 20; ++i) {
			m->name[2 * i] = hx[m->hash[i] >> 4];
			m->name[2 * i + 1] = hx[m->hash[i] & 15];
		}
		m->name[40] = 0;
	}
	return 1;
}

/* --- the info dictionary --- */
int xu_info_parse(const char *d, size_t n, struct XuInfo *out, char *err,
		  size_t errn)
{
	const char *end = d + n;
	const char *ve, *v;
	int64_t len = 0, plen = 0;
	size_t sn;

	memset(out, 0, sizeof(*out));
	if (xu_ben_skip(d, end, 0) != end || *d != 'd') {
		snprintf(err, errn, "the torrent's info is not a dictionary");
		return 0;
	}
	if (xu_ben_get(d, end, "files", NULL)) {
		snprintf(err, errn,
			 "the torrent has several files (one zip expected)");
		return 0;
	}
	if (!xu_ben_int(xu_ben_get(d, end, "length", &ve), end, &len) ||
	    len <= 0 ||
	    !xu_ben_int(xu_ben_get(d, end, "piece length", &ve), end, &plen) ||
	    plen < 1024 || plen > (64 << 20)) {
		snprintf(
			err, errn,
			"the torrent's info has no usable length or piece length");
		return 0;
	}
	v = xu_ben_str(xu_ben_get(d, end, "pieces", &ve), end, &sn);
	uint64_t np = ((uint64_t)len + (uint64_t)plen - 1) / (uint64_t)plen;

	if (!v || sn != np * 20) {
		snprintf(err, errn,
			 "the torrent's piece hashes do not match its length");
		return 0;
	}
	const char *nm = xu_ben_str(xu_ben_get(d, end, "name", &ve), end, &sn);

	if (nm && sn < sizeof(out->name))
		memcpy(out->name, nm, sn);
	out->length = (uint64_t)len;
	out->piece_len = (uint32_t)plen;
	out->npieces = (uint32_t)np;
	out->hashes = (const uint8_t *)v;
	return 1;
}

/* --- JSON (the launcher API's list) --- */
struct Js {
	const char *p;
	const char *end;
};

static void js_ws(struct Js *j)
{
	while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' ||
				 *j->p == '\n' || *j->p == '\r'))
		++j->p;
}

/* A string into out (NULL: skipped). 1 on success. */
static int js_str(struct Js *j, char *out, size_t cap)
{
	js_ws(j);
	if (j->p >= j->end || *j->p != '"')
		return 0;
	size_t o = 0;

	for (++j->p; j->p < j->end && *j->p != '"'; ++j->p) {
		int c = (unsigned char)*j->p;

		if (c == '\\') {
			if (++j->p >= j->end)
				return 0;
			c = *j->p;
			if (c == 'n')
				c = '\n';
			else if (c == 't')
				c = '\t';
			else if (c == 'r')
				c = '\r';
			else if (c == 'b' || c == 'f')
				c = ' ';
			else if (c == 'u') {
				if (j->end - j->p < 5)
					return 0;
				int v = 0;

				for (int i = 1; i <= 4; ++i) {
					int h = hexv(j->p[i]);

					if (h < 0)
						return 0;
					v = v * 16 + h;
				}
				j->p += 4;
				c = v < 128 ? v : '?';
			}
		}
		if (out && o + 1 < cap)
			out[o++] = (char)c;
	}
	if (j->p >= j->end)
		return 0;
	++j->p;
	if (out && cap)
		out[o] = 0;
	return 1;
}

static int js_skip(struct Js *j, int depth)
{
	js_ws(j);
	if (j->p >= j->end || depth > 32)
		return 0;
	char c = *j->p;

	if (c == '"')
		return js_str(j, NULL, 0);
	if (c == '{' || c == '[') {
		char close = c == '{' ? '}' : ']';
		++j->p;
		js_ws(j);
		if (j->p < j->end && *j->p == close)
			return ++j->p, 1;
		for (;;) {
			if (c == '{') {
				if (!js_str(j, NULL, 0))
					return 0;
				js_ws(j);
				if (j->p >= j->end || *j->p++ != ':')
					return 0;
			}
			if (!js_skip(j, depth + 1))
				return 0;
			js_ws(j);
			if (j->p < j->end && *j->p == ',') {
				++j->p;
				continue;
			}
			if (j->p < j->end && *j->p == close)
				return ++j->p, 1;
			return 0;
		}
	}
	const char *s = j->p;

	while (j->p < j->end && (isalnum((unsigned char)*j->p) ||
				 *j->p == '-' || *j->p == '+' || *j->p == '.'))
		++j->p;
	return j->p > s;
}

static void entry_free(struct XuEntry *e)
{
	free(e->magnet);
	for (int i = 0; i < e->ndelete; ++i)
		free(e->del[i]);
	memset(e, 0, sizeof(*e));
}

void xu_list_free(struct XuList *l)
{
	for (int i = 0; i < l->n; ++i)
		entry_free(&l->e[i]);
	free(l->e);
	l->e = NULL;
	l->n = 0;
}

static char *js_strdup(struct Js *j)
{
	struct Js k = *j;

	if (!js_str(&k, NULL, 0))
		return NULL;
	size_t n = (size_t)(k.p - j->p);
	char *s = (char *)malloc(n + 1);

	if (s && !js_str(j, s, n + 1)) {
		free(s);
		s = NULL;
	}
	return s;
}

static int entry_parse(struct Js *j, struct XuEntry *e)
{
	js_ws(j);
	if (j->p >= j->end || *j->p != '{')
		return 0;
	++j->p;
	js_ws(j);
	if (j->p < j->end && *j->p == '}')
		return ++j->p, 1;
	for (;;) {
		char key[32];

		if (!js_str(j, key, sizeof(key)))
			return 0;
		js_ws(j);
		if (j->p >= j->end || *j->p++ != ':')
			return 0;
		js_ws(j);
		if (!strcmp(key, "version") && j->p < j->end &&
		    isdigit((unsigned char)*j->p)) {
			e->version = (int)strtol(j->p, NULL, 10);
			if (!js_skip(j, 1))
				return 0;
		} else if (!strcmp(key, "marketingVersion") && j->p < j->end &&
			   *j->p == '"') {
			if (!js_str(j, e->marketing, sizeof(e->marketing)))
				return 0;
		} else if (!strcmp(key, "updateZipName") && j->p < j->end &&
			   *j->p == '"') {
			if (!js_str(j, e->zip, sizeof(e->zip)))
				return 0;
		} else if (!strcmp(key, "updateMagnetLink") && j->p < j->end &&
			   *j->p == '"') {
			free(e->magnet);
			e->magnet = js_strdup(j);
			if (!e->magnet)
				return 0;
		} else if (!strcmp(key, "deleteFiles") && j->p < j->end &&
			   *j->p == '[') {
			++j->p;
			js_ws(j);
			while (j->p < j->end && *j->p != ']') {
				char *s = js_strdup(j);

				if (!s)
					return 0;
				if (e->ndelete < XU_MAX_DELETE)
					e->del[e->ndelete++] = s;
				else
					free(s);
				js_ws(j);
				if (j->p < j->end && *j->p == ',') {
					++j->p;
					js_ws(j);
				}
			}
			if (j->p >= j->end)
				return 0;
			++j->p;
		} else if (!js_skip(j, 1))
			return 0;
		js_ws(j);
		if (j->p < j->end && *j->p == ',') {
			++j->p;
			continue;
		}
		if (j->p < j->end && *j->p == '}')
			return ++j->p, 1;
		return 0;
	}
}

static int entry_order(const void *a, const void *b)
{
	return ((const struct XuEntry *)a)->version -
	       ((const struct XuEntry *)b)->version;
}

int xu_list_parse(const char *json, struct XuList *l, char *err, size_t errn)
{
	struct Js j = { json, json + strlen(json) };

	memset(l, 0, sizeof(*l));
	js_ws(&j);
	if (j.p >= j.end || *j.p != '[') {
		snprintf(err, errn, "the update list is not a JSON array");
		return 0;
	}
	++j.p;
	int cap = 0;

	for (;;) {
		js_ws(&j);
		if (j.p < j.end && *j.p == ']')
			break;
		if (l->n == cap) {
			int nc = cap ? cap * 2 : 32;
			struct XuEntry *ne = (struct XuEntry *)realloc(
				l->e, (size_t)nc * sizeof(*ne));
			if (!ne)
				goto bad;
			l->e = ne;
			cap = nc;
		}
		struct XuEntry *e = &l->e[l->n];

		memset(e, 0, sizeof(*e));
		if (!entry_parse(&j, e)) {
			entry_free(e);
			goto bad;
		}
		l->n++;
		js_ws(&j);
		if (j.p < j.end && *j.p == ',')
			++j.p;
		else if (!(j.p < j.end && *j.p == ']'))
			goto bad;
	}
	if (l->n > 1)
		qsort(l->e, (size_t)l->n, sizeof(*l->e), entry_order);
	return 1;
bad:
	xu_list_free(l);
	snprintf(err, errn, "the update list is malformed JSON");
	return 0;
}

int xu_version_cmp(const char *a, const char *b)
{
	while (*a || *b) {
		long x = strtol(a, (char **)&a, 10),
		     y = strtol(b, (char **)&b, 10);
		if (x != y)
			return x < y ? -1 : 1;
		while (*a && *a != '.')
			++a;
		while (*b && *b != '.')
			++b;
		if (*a == '.')
			++a;
		if (*b == '.')
			++b;
	}
	return 0;
}

int xu_installed_number(const struct XuList *l, const char *marketing,
			int number)
{
	if (number > 0)
		return number;
	int best = -1;

	for (int i = 0; i < l->n; ++i)
		if (marketing &&
		    !xu_version_cmp(l->e[i].marketing, marketing) &&
		    l->e[i].version > best)
			best = l->e[i].version;
	return best;
}

int xu_version_file_parse(const char *text, char *marketing, size_t n,
			  int *number)
{
	struct Js j = { text, text + strlen(text) };
	int got = 0;
	*number = 0;
	if (n)
		marketing[0] = 0;
	js_ws(&j);
	if (j.p >= j.end || *j.p != '{')
		return 0;
	++j.p;
	for (;;) {
		char key[32];

		js_ws(&j);
		if (j.p < j.end && *j.p == '}')
			break;
		if (!js_str(&j, key, sizeof(key)))
			return 0;
		js_ws(&j);
		if (j.p >= j.end || *j.p++ != ':')
			return 0;
		js_ws(&j);
		if (!strcmp(key, "version") && j.p < j.end && *j.p == '"') {
			if (!js_str(&j, marketing, n))
				return 0;
			got = 1;
		} else if (!strcmp(key, "update") && j.p < j.end &&
			   isdigit((unsigned char)*j.p)) {
			*number = (int)strtol(j.p, NULL, 10);
			if (!js_skip(&j, 1))
				return 0;
		} else if (!js_skip(&j, 1))
			return 0;
		js_ws(&j);
		if (j.p < j.end && *j.p == ',')
			++j.p;
	}
	return got && marketing[0] && isdigit((unsigned char)marketing[0]);
}

/* --- paths --- */
#define GAME_PREFIX "SquareEnix/FINAL FANTASY XI/"

int xu_map_path(const char *zpath, char *out, size_t cap)
{
	char t[512];
	size_t n = strlen(zpath);

	if (!n || n >= sizeof(t))
		return -1;
	for (size_t i = 0; i <= n; ++i)
		t[i] = zpath[i] == '\\' ? '/' : zpath[i];
	if (t[0] == '/' || strchr(t, ':'))
		return -1;
	/* Every part: not empty in the middle, not "." or "..". */
	for (const char *p = t; *p;) {
		size_t k = strcspn(p, "/");

		if ((k == 1 && p[0] == '.') ||
		    (k == 2 && p[0] == '.' && p[1] == '.'))
			return -1;
		p += k;
		if (*p == '/')
			++p;
	}
	size_t pn = sizeof(GAME_PREFIX) - 1;

	if (n <= pn || strncasecmp(t, GAME_PREFIX, pn))
		return 0;
	const char *rest = t + pn;

	while (*rest == '/')
		++rest;
	if (!*rest || strlen(rest) >= cap)
		return *rest ? -1 : 0;
	strcpy(out, rest);
	return 1;
}
