/*
 * The updater's network: name lookups, HTTP(S) GETs for the launcher API and
 * HTTP trackers, and peers from the trackers (BEP 3's HTTP announce, BEP 15's
 * UDP one, all UDP trackers at once from one socket).
 *
 * Sockets are non-blocking and every wait is a poll in short steps, so a cancel
 * is seen. On the Wii the calls go through net_wii.h, because IOS answers one
 * socket call at a time.
 */
#include <errno.h>
#include <stdarg.h>
#include <strings.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#if defined(__wii__)
#include "net_wii.h"
#endif

#if defined(XI_UPDATE_TLS)
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>
#endif

#include "xu_internal.h"

/*
 * IOS has no signals and refuses flags it does not know. libogc defines
 * MSG_NOSIGNAL, but every send with it failed on the console, so TLS handshakes
 * failed too.
 */
#if defined(__wii__)
#undef MSG_NOSIGNAL
#endif
#if !defined(MSG_NOSIGNAL)
#define MSG_NOSIGNAL 0
#endif

uint64_t xu_now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

void xu_sleep_ms(int ms)
{
	usleep((useconds_t)ms * 1000u);
}

int xu_net_init(void)
{
#if defined(XI_UPDATE_TLS)
	static int psa;

	if (!psa)
		psa = psa_crypto_init() == PSA_SUCCESS;
	return psa ? 0 : -1;
#else
	return 0;
#endif
}

int xu_resolve(const char *host, uint32_t *ip)
{
	struct in_addr a;

	if (inet_pton(AF_INET, host, &a) == 1) {
		*ip = ntohl(a.s_addr);
		return 1;
	}
	struct addrinfo hints, *res = NULL;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
		return 0;
	*ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
	freeaddrinfo(res);
	return 1;
}

static void nonblock(int s)
{
	int f = fcntl(s, F_GETFL, 0);

	fcntl(s, F_SETFL, (f < 0 ? 0 : f) | O_NONBLOCK);
}

/* --- a TCP connection, TLS or not --- */
struct Conn {
	int s;
	int tls;
	uint64_t deadline;
	int *cancel;
	/*
	 * The socket's errno when a send or receive failed: the cause behind a
	 * TLS error.
	 */
	int send_errno, recv_errno;
#if defined(XI_UPDATE_TLS)
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
#endif
};

/*
 * Waits until s is ready for ev, the deadline passes or a cancel comes. 1
 * ready, 0 not.
 */
static int wait_for(struct Conn *c, short ev)
{
	for (;;) {
		if (xu_cancelled(c->cancel))
			return 0;
		uint64_t now = xu_now_ms();

		if (now >= c->deadline)
			return 0;
		struct pollfd p = { c->s, ev, 0 };
		int r = poll(&p, 1, 200);

		if (r > 0)
			return 1;
		if (r < 0 && errno != EINTR)
			return 0;
	}
}

static int raw_send(struct Conn *c, const void *p, size_t n)
{
	size_t done = 0;

	while (done < n) {
		long k = (long)send(c->s, (const char *)p + done, n - done,
				    MSG_NOSIGNAL);
		if (k > 0) {
			done += (size_t)k;
			continue;
		}
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
		    wait_for(c, POLLOUT))
			continue;
		c->send_errno = k < 0 ? errno : -1;
		return -1;
	}
	return (int)n;
}

/* Bytes read, 0 when the peer closed, -1 on error or time out. */
static long raw_recv(struct Conn *c, void *p, size_t n)
{
	for (;;) {
		long k = (long)recv(c->s, p, n, 0);

		if (k >= 0)
			return k;
		if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
		    wait_for(c, POLLIN))
			continue;
		c->recv_errno = errno;
		return -1;
	}
}

#if defined(XI_UPDATE_TLS)
static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	return raw_send((struct Conn *)ctx, buf, len) < 0 ?
		       MBEDTLS_ERR_SSL_INTERNAL_ERROR :
		       (int)len;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
	long n = raw_recv((struct Conn *)ctx, buf, len);

	return n < 0  ? MBEDTLS_ERR_SSL_TIMEOUT :
	       n == 0 ? MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY :
			(int)n;
}
#endif

static void conn_close(struct Conn *c)
{
#if defined(XI_UPDATE_TLS)
	if (c->tls) {
		mbedtls_ssl_free(&c->ssl);
		mbedtls_ssl_config_free(&c->conf);
	}
#endif
	if (c->s >= 0)
		close(c->s);
	c->s = -1;
}

int xu_tcp_connect(uint32_t ip, uint16_t port)
{
	int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

	if (s < 0)
		return -1;
	nonblock(s);
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(ip);
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0 &&
	    errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EAGAIN) {
		close(s);
		return -1;
	}
	return s;
}

int xu_tcp_connected(int s, uint32_t ip, uint16_t port)
{
	/*
	 * Asking connect again once the socket is writable gives 0 or EISCONN
	 * when connected. IOS finishes a connect that way, and so does
	 * net_wii.c's blocking one. Elsewhere it gives the attempt's error.
	 */
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(ip);
	if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 ||
	    errno == EISCONN)
		return 1;
	return errno == EINPROGRESS || errno == EALREADY || errno == EAGAIN ||
			       errno == EWOULDBLOCK ?
		       0 :
		       -1;
}

static int conn_open(struct Conn *c, const struct XuUrl *u, int timeout_ms,
		     char *err, size_t errn)
{
	uint32_t ip;

	c->s = -1;
	c->tls = 0;
	c->send_errno = c->recv_errno = 0;
	c->deadline = xu_now_ms() + (uint64_t)timeout_ms;
	if (!xu_resolve(u->host, &ip)) {
		snprintf(err, errn, "cannot resolve %s", u->host);
		return 0;
	}
	c->s = xu_tcp_connect(ip, u->port);
	int up = c->s < 0 ? -1 : 0;

	while (!up && wait_for(c, POLLOUT)) {
		up = xu_tcp_connected(c->s, ip, u->port);
		if (!up)
			xu_sleep_ms(20);
	}
	if (up != 1) {
		snprintf(err, errn, "cannot reach %s:%u", u->host, u->port);
		conn_close(c);
		return 0;
	}
	int e = 0;
	socklen_t el = sizeof(e);

	if (getsockopt(c->s, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e) {
		snprintf(err, errn, "cannot reach %s:%u (%d)", u->host, u->port,
			 e);
		conn_close(c);
		return 0;
	}
	if (u->scheme != 1)
		return 1;
#if defined(XI_UPDATE_TLS)
	c->tls = 1;
	mbedtls_ssl_init(&c->ssl);
	mbedtls_ssl_config_init(&c->conf);
	int r;

	if (xu_net_init() ||
	    mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
					MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT)) {
		snprintf(err, errn, "TLS setup failed");
		conn_close(c);
		return 0;
	}
	/*
	 * No certificate store on the console, as for the LandSandBoat sign-in.
	 * What the API says is checked later: every byte of an update against
	 * the info hash its magnet names.
	 */
	mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
	if (mbedtls_ssl_setup(&c->ssl, &c->conf) ||
	    mbedtls_ssl_set_hostname(&c->ssl, u->host)) {
		snprintf(err, errn, "TLS setup failed");
		conn_close(c);
		return 0;
	}
	mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
	while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0)
		if (r != MBEDTLS_ERR_SSL_WANT_READ &&
		    r != MBEDTLS_ERR_SSL_WANT_WRITE) {
			char text[96] = "";

			mbedtls_strerror(r, text, sizeof(text));
			int n = snprintf(
				err, errn,
				"TLS handshake with %s failed (-0x%04x: %s)",
				u->host, (unsigned int)-r, text);
			if ((c->send_errno || c->recv_errno) && n > 0 &&
			    (size_t)n < errn)
				snprintf(err + n, errn - (size_t)n,
					 "; the socket's %s failed: %s (%d)",
					 c->send_errno ? "send" : "receive",
					 c->send_errno > 0 ?
						 strerror(c->send_errno) :
					 c->recv_errno > 0 ?
						 strerror(c->recv_errno) :
						 "short",
					 c->send_errno ? c->send_errno :
							 c->recv_errno);
			conn_close(c);
			return 0;
		}
	return 1;
#else
	snprintf(err, errn, "https: no TLS in this build");
	conn_close(c);
	return 0;
#endif
}

static int conn_send(struct Conn *c, const char *p, size_t n)
{
#if defined(XI_UPDATE_TLS)
	if (c->tls) {
		size_t done = 0;

		while (done < n) {
			int r = mbedtls_ssl_write(
				&c->ssl, (const unsigned char *)p + done,
				n - done);
			if (r == MBEDTLS_ERR_SSL_WANT_READ ||
			    r == MBEDTLS_ERR_SSL_WANT_WRITE)
				continue;
			if (r <= 0)
				return -1;
			done += (size_t)r;
		}
		return (int)n;
	}
#endif
	return raw_send(c, p, n);
}

static long conn_recv(struct Conn *c, char *p, size_t n)
{
#if defined(XI_UPDATE_TLS)
	if (c->tls)
		for (;;) {
			int r = mbedtls_ssl_read(&c->ssl, (unsigned char *)p,
						 n);
			if (r == MBEDTLS_ERR_SSL_WANT_READ ||
			    r == MBEDTLS_ERR_SSL_WANT_WRITE
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
			    || r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
#endif
			)
				continue;
			if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0)
				return 0;
			return r < 0 ? -1 : r;
		}
#endif
	return raw_recv(c, p, n);
}

/* --- HTTP GET --- */
static const char *header(const char *h, const char *hend, const char *name)
{
	size_t n = strlen(name);

	for (const char *p = h; p < hend;) {
		const char *e = strstr(p, "\r\n");

		if (!e || e > hend)
			e = hend;
		if ((size_t)(e - p) > n && !strncasecmp(p, name, n) &&
		    p[n] == ':') {
			p += n + 1;
			while (*p == ' ')
				++p;
			return p;
		}
		p = e + 2;
	}
	return NULL;
}

static int get_once(const char *url, char **body, size_t *bn, size_t max,
		    int timeout_ms, int *cancel, char *loc, size_t locn,
		    char *err, size_t errn)
{
	struct XuUrl u;
	struct Conn c;

	if (!xu_url_parse(url, &u) || u.scheme == 2) {
		snprintf(err, errn, "bad URL %.80s", url);
		return -1;
	}
	c.cancel = cancel;
	if (!conn_open(&c, &u, timeout_ms, err, errn))
		return -1;
	char req[768];
	int rn = snprintf(
		req, sizeof(req),
		"GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: xi-on-anything\r\nAccept: */*\r\n"
		"Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
		u.path, u.host);
	if (rn >= (int)sizeof(req) || conn_send(&c, req, (size_t)rn) < 0) {
		snprintf(err, errn, "%s: the request was not sent", u.host);
		conn_close(&c);
		return -1;
	}
	size_t cap = 16384, n = 0;
	char *b = (char *)malloc(cap + 1);
	long k;

	while (b && (k = conn_recv(&c, b + n, cap - n)) > 0) {
		n += (size_t)k;
		if (n == cap) {
			if (cap >= max + 4096)
				break;
			char *nb = (char *)realloc(b, cap * 2 + 1);

			if (!nb) {
				free(b);
				b = NULL;
			}
			b = nb;
			cap *= 2;
		}
	}
	conn_close(&c);
	if (!b) {
		snprintf(err, errn, "out of memory");
		return -1;
	}
	b[n] = 0;
	char *hend = strstr(b, "\r\n\r\n");
	int status = 0;

	if (!hend || sscanf(b, "HTTP/%*d.%*d %d", &status) != 1) {
		snprintf(err, errn, "%s: no HTTP reply%s", u.host,
			 xu_cancelled(cancel) ? " (cancelled)" : "");
		free(b);
		return -1;
	}
	if (status >= 300 && status < 400) {
		const char *l = header(b, hend, "Location");
		size_t ln = l ? strcspn(l, "\r\n") : 0;

		free(b);
		if (!l || ln >= locn) {
			snprintf(err, errn, "%s: a redirect without a place",
				 u.host);
			return -1;
		}
		memcpy(loc, l, ln);
		loc[ln] = 0;
		return 1;
	}
	if (status != 200) {
		snprintf(err, errn, "%s: HTTP %d", u.host, status);
		free(b);
		return -1;
	}
	char *p = hend + 4;
	size_t len = n - (size_t)(p - b);
	const char *te = header(b, hend, "Transfer-Encoding");

	if (te && !strncasecmp(te, "chunked", 7)) {
		/* Join the chunks in place. */
		char *r = p, *w = p, *end = p + len;

		for (;;) {
			char *e;
			unsigned long cn = strtoul(r, &e, 16);
			char *nl = strstr(e, "\r\n");

			if (!nl || e == r)
				break;
			r = nl + 2;
			if (!cn || (size_t)(end - r) < cn) {
				if (cn)
					len = (size_t)-1;
				break;
			}
			memmove(w, r, cn);
			w += cn;
			r += cn + 2;
			if (r > end)
				break;
		}
		if (len != (size_t)-1)
			len = (size_t)(w - p);
	} else {
		const char *cl = header(b, hend, "Content-Length");

		if (cl && strtoull(cl, NULL, 10) != len)
			len = (size_t)-1;
	}
	if (len == (size_t)-1 || len > max) {
		snprintf(err, errn, "%s: the reply was cut short or too long",
			 u.host);
		free(b);
		return -1;
	}
	memmove(b, p, len);
	b[len] = 0;
	*body = b, *bn = len;
	return 0;
}

int xu_http_get(const char *url, char **body, size_t *n, size_t max,
		int timeout_ms, int *cancel, char *err, size_t errn)
{
	char loc[2][512];
	const char *at = url;

	for (int i = 0; i < 4; ++i) {
		int r = get_once(at, body, n, max, timeout_ms, cancel,
				 loc[i & 1], sizeof(loc[0]), err, errn);
		if (r <= 0)
			return r;
		at = loc[i & 1];
	}
	snprintf(err, errn, "too many redirects");
	return -1;
}

/* --- trackers --- */
int xu_loopback_ok; /* the host tests' swarm is on 127.0.0.1 */

int xu_add_peer(struct XuPeerAddr *peers, int n, int cap, uint32_t ip,
		uint16_t port)
{
	if (!ip || !port || (ip >> 24) == 0 ||
	    ((ip >> 24) == 127 && !xu_loopback_ok) || (ip >> 28) >= 14)
		return n; /* nothing, loopback or multicast */
	for (int i = 0; i < n; ++i)
		if (peers[i].ip == ip && peers[i].port == port)
			return n;
	if (n < cap) {
		peers[n].ip = ip;
		peers[n].port = port;
		++n;
	}
	return n;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

int xu_tracker_http_reply(const char *b, size_t n, struct XuPeerAddr *peers,
			  int have, int cap, char *err, size_t errn)
{
	const char *end = b + n, *ve;
	size_t sn;

	if (!n || *b != 'd' || !xu_ben_skip(b, end, 0)) {
		snprintf(err, errn, "not a tracker reply");
		return -1;
	}
	const char *f =
		xu_ben_str(xu_ben_get(b, end, "failure reason", &ve), end, &sn);
	if (f) {
		snprintf(err, errn, "tracker: %.*s", (int)(sn > 100 ? 100 : sn),
			 f);
		return -1;
	}
	const char *pv = xu_ben_get(b, end, "peers", &ve);

	if (!pv) {
		snprintf(err, errn, "tracker reply without peers");
		return -1;
	}
	int start = have;
	const uint8_t *s = (const uint8_t *)xu_ben_str(pv, end, &sn);

	if (s)
		for (size_t i = 0; i + 6 <= sn; i += 6)
			have = xu_add_peer(peers, have, cap, be32(s + i),
					   (uint16_t)(s[i + 4] << 8 |
						      s[i + 5]));
	/* The long form: a list of dictionaries with "ip" (text) and "port". */
	else if (*pv == 'l')
		for (const char *d = pv + 1; d && d < ve && *d == 'd';) {
			const char *de = xu_ben_skip(d, end, 1);
			int64_t port = 0;
			size_t in;
			const char *ip = xu_ben_str(
				xu_ben_get(d, de, "ip", NULL), de, &in);
			struct in_addr a;
			char t[48];

			if (ip && in < sizeof(t) &&
			    xu_ben_int(xu_ben_get(d, de, "port", NULL), de,
				       &port)) {
				memcpy(t, ip, in);
				t[in] = 0;
				if (inet_pton(AF_INET, t, &a) == 1)
					have = xu_add_peer(peers, have, cap,
							   ntohl(a.s_addr),
							   (uint16_t)port);
			}
			d = de;
		}
	return have - start;
}

struct Udp {
	uint32_t ip;
	uint16_t port;
	/*
	 * 0 connect to send, 1 waiting for it, 2 announce to send, 3 waiting, 4
	 * done.
	 */
	uint8_t state, tries;
	uint32_t tid;
	uint64_t conn, sent;
	int name; /* the tracker's index in the magnet */
};

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}
static void put64(uint8_t *p, uint64_t v)
{
	put32(p, (uint32_t)(v >> 32));
	put32(p + 4, (uint32_t)v);
}

static void logf_(void (*log)(void *, const char *), void *user,
		  const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void logf_(void (*log)(void *, const char *), void *user,
		  const char *fmt, ...)
{
	if (!log)
		return;
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	log(user, line);
}

static int udp_trackers(const struct XuMagnet *m, const struct XuAnnounce *a,
			struct XuPeerAddr *peers, int n, int cap, int want,
			int timeout_ms, int *cancel,
			void (*log)(void *, const char *), void *user)
{
	struct Udp *t = (struct Udp *)calloc(XU_MAX_TRACKERS, sizeof(*t));
	int nt = 0, answered = 0, start = n;

	if (!t)
		return n;
	for (int i = 0; i < m->ntr && !xu_cancelled(cancel); ++i) {
		struct XuUrl u;
		uint32_t ip;

		if (!xu_url_parse(m->tr[i], &u) || u.scheme != 2)
			continue;
		if (!xu_resolve(u.host, &ip))
			continue;
		int dup = 0;

		for (int k = 0; k < nt; ++k)
			dup |= t[k].ip == ip && t[k].port == u.port;
		if (!dup) {
			t[nt].ip = ip;
			t[nt].port = u.port;
			t[nt].name = i;
			t[nt].tid = (uint32_t)(xu_now_ms() * 2654435761u) ^
				    (uint32_t)nt;
			++nt;
		}
	}
	int s = nt ? socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : -1;

	if (s < 0) {
		free(t);
		return n;
	}
	nonblock(s);
	uint64_t end = xu_now_ms() + (uint64_t)timeout_ms;
	uint8_t pkt[1500];

	while (xu_now_ms() < end && !xu_cancelled(cancel) && n < want) {
		int busy = 0;
		uint64_t now = xu_now_ms();

		for (int k = 0; k < nt; ++k) {
			struct Udp *u = &t[k];

			if (u->state == 4)
				continue;
			busy = 1;
			if ((u->state == 1 || u->state == 3) &&
			    now - u->sent > 3000) {
				if (u->tries >= 3) {
					u->state = 4;
					continue;
				}
				u->state = u->state == 1 ? 0 : 2;
			}
			if (u->state != 0 && u->state != 2)
				continue;
			size_t len;

			u->tid += 0x9E3779B9u;
			if (u->state == 0) {
				put64(pkt, 0x41727101980ull);
				put32(pkt + 8, 0);
				put32(pkt + 12, u->tid);
				len = 16;
			} else {
				put64(pkt, u->conn);
				put32(pkt + 8, 1);
				put32(pkt + 12, u->tid);
				memcpy(pkt + 16, a->hash, 20);
				memcpy(pkt + 36, a->peer_id, 20);
				put64(pkt + 56, a->downloaded);
				put64(pkt + 64, a->left);
				put64(pkt + 72, 0);
				put32(pkt + 80, 2);
				put32(pkt + 84, 0);
				put32(pkt + 88, u->tid ^ 0x5A5A5A5Au);
				put32(pkt + 92, 0xFFFFFFFFu);
				pkt[96] = (uint8_t)(a->port >> 8);
				pkt[97] = (uint8_t)a->port;
				len = 98;
			}
			struct sockaddr_in to;

			memset(&to, 0, sizeof(to));
			to.sin_family = AF_INET;
			to.sin_port = htons(u->port);
			to.sin_addr.s_addr = htonl(u->ip);
			sendto(s, (const char *)pkt, len, 0,
			       (struct sockaddr *)&to, sizeof(to));
			u->sent = now;
			u->tries++;
			u->state++;
		}
		if (!busy)
			break;
		struct pollfd p = { s, POLLIN, 0 };

		if (poll(&p, 1, 100) <= 0)
			continue;
		for (;;) {
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			long k = (long)recvfrom(s, (char *)pkt, sizeof(pkt), 0,
						(struct sockaddr *)&from, &fl);
			if (k < 8)
				break;
			uint32_t action = be32(pkt), tid = be32(pkt + 4);

			for (int i = 0; i < nt; ++i) {
				struct Udp *u = &t[i];

				if (u->tid != tid ||
				    u->ip != ntohl(from.sin_addr.s_addr))
					continue;
				if (action == 0 && u->state == 1 && k >= 16) {
					u->conn = (uint64_t)be32(pkt + 8)
							  << 32 |
						  be32(pkt + 12);
					u->state = 2;
					u->tries = 0;
				} else if (action == 1 && u->state == 3 &&
					   k >= 20) {
					int before = n;

					for (long o = 20; o + 6 <= k; o += 6) {
						const uint8_t *q = pkt + o;
						uint16_t port =
							(uint16_t)(q[4] << 8 |
								   q[5]);

						n = xu_add_peer(peers, n, cap,
								be32(q), port);
					}
					u->state = 4;
					++answered;
					logf_(log, user,
					      "[update] tracker %s: %u seeders, %u leechers, %d new peers",
					      m->tr[u->name], be32(pkt + 16),
					      be32(pkt + 12), n - before);
				} else if (action == 3)
					u->state = 4;
			}
		}
	}
	close(s);
	logf_(log, user, "[update] UDP trackers: %d of %d answered, %d peers",
	      answered, nt, n - start);
	free(t);
	return n;
}

int xu_trackers(const struct XuMagnet *m, const struct XuAnnounce *a,
		struct XuPeerAddr *peers, int n, int cap, int want,
		int timeout_ms, int *cancel, void (*log)(void *, const char *),
		void *user)
{
	n = udp_trackers(m, a, peers, n, cap, want, timeout_ms, cancel, log,
			 user);
	for (int i = 0; i < m->ntr && n < want && !xu_cancelled(cancel); ++i) {
		struct XuUrl u;

		if (!xu_url_parse(m->tr[i], &u) || u.scheme == 2)
			continue;
#if !defined(XI_UPDATE_TLS)
		if (u.scheme == 1)
			continue;
#endif
		char url[1024], q[64 * 3 + 1];
		static const char hx[] = "0123456789ABCDEF";
		size_t o = 0;

		for (int k = 0; k < 20; ++k) {
			q[o++] = '%';
			q[o++] = hx[a->hash[k] >> 4];
			q[o++] = hx[a->hash[k] & 15];
		}
		q[o] = 0;
		char id[64];

		o = 0;
		for (int k = 0; k < 20; ++k) {
			id[o++] = '%';
			id[o++] = hx[a->peer_id[k] >> 4];
			id[o++] = hx[a->peer_id[k] & 15];
		}
		id[o] = 0;
		snprintf(
			url, sizeof(url),
			"%s%cinfo_hash=%s&peer_id=%s&port=%u&uploaded=0&downloaded=%llu&left=%llu&compact=1&numwant=80&event=started",
			m->tr[i], strchr(m->tr[i], '?') ? '&' : '?', q, id,
			a->port, (unsigned long long)a->downloaded,
			(unsigned long long)a->left);
		char *body = NULL;
		size_t bn = 0;
		char err[160];

		if (xu_http_get(url, &body, &bn, 256 * 1024, 8000, cancel, err,
				sizeof(err))) {
			logf_(log, user, "[update] tracker %s: %s", m->tr[i],
			      err);
			continue;
		}
		int k = xu_tracker_http_reply(body, bn, peers, n, cap, err,
					      sizeof(err));
		free(body);
		if (k < 0)
			logf_(log, user, "[update] tracker %s: %s", m->tr[i],
			      err);
		else {
			n += k;
			logf_(log, user, "[update] tracker %s: %d new peers",
			      m->tr[i], k);
		}
	}
	return n;
}
