#define NI_IMPL
#include "net_wii.h"
#include "host_wii.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <network.h>

/* net_fcntl's flag: IOS's, not newlib's O_NONBLOCK. */
#define IOS_O_NONBLOCK 4
#define SOCKS 256
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define g_ios xi_ios_lock
static struct {
	uint8_t used, nonblock, has_peer;
	/* SO_RCVTIMEO and SO_SNDTIMEO in ms, 0 for none. */
	int rcv_ms, snd_ms;
	struct sockaddr_in peer;
	/*
	 * What a MSG_PEEK took, which the next reads get first. Dolphin's IOS
	 * fails MSG_PEEK, so IOS is never asked to peek.
	 */
	unsigned char *held;
	size_t nheld, cap;
} g_s[SOCKS];

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/*
 * IOS's error numbers to newlib's errno. IOS's list is POSIX's names in
 * alphabetical order, with "not implemented" read as EIO. libogc may have
 * translated already, so newlib's own
 * numbers for the ones that steer the waits pass through. FFXI_NET_LOG=1
 * logs each failing call's raw number.
 */
static int ios_errno(int e)
{
	static const int list[] = { 0,		 E2BIG,		EACCES,
				    EADDRINUSE,	 EADDRNOTAVAIL, EAFNOSUPPORT,
				    EAGAIN,	 EALREADY,	EBADF,
				    EBADMSG,	 EBUSY,		ECANCELED,
				    ECHILD,	 ECONNABORTED,	ECONNREFUSED,
				    ECONNRESET,	 EDEADLK,	EDESTADDRREQ,
				    EDOM,	 EDQUOT,	EEXIST,
				    EFAULT,	 EFBIG,		EHOSTUNREACH,
				    EIDRM,	 EILSEQ,	EINPROGRESS,
				    EINTR,	 EINVAL,	EIO,
				    EISCONN,	 EISDIR,	ELOOP,
				    EMFILE,	 EMLINK,	EMSGSIZE,
				    EMULTIHOP,	 ENAMETOOLONG,	ENETDOWN,
				    ENETRESET,	 ENETUNREACH,	ENFILE,
				    ENOBUFS,	 ENODATA,	ENODEV,
				    ENOENT,	 ENOEXEC,	ENOLCK,
				    ENOLINK,	 ENOMEM,	ENOMSG,
				    ENOPROTOOPT, ENOSPC,	ENOSR,
				    ENOSTR,	 EIO,		ENOTCONN };
	if (e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS ||
	    e == EALREADY || e == EISCONN)
		return e;
	/* Dolphin's IOS answer to a non-blocking read with nothing there. */
	if (e == 139)
		return EAGAIN;
	return e > 0 && e < (int)ARRAY_SIZE(list) ? list[e] : EIO;
}

static int fail(const char *what, int r)
{
	static int log = -1;

	if (log < 0)
		log = getenv("FFXI_NET_LOG") && *getenv("FFXI_NET_LOG") == '1';
	errno = ios_errno(-r);
	if (log && errno != EAGAIN)
		fprintf(stderr, "[net] %s: IOS %d (errno %d)\n", what, r,
			errno);
	return -1;
}

static int ok(int s)
{
	return s >= 0 && s < SOCKS && g_s[s].used;
}

/* 1 once s is ready for events, 0 after timeout_ms (-1: no limit). */
static int wait_ready(int s, unsigned int events, int timeout_ms)
{
	uint64_t end = timeout_ms < 0 ? UINT64_MAX :
					now_ms() + (uint64_t)timeout_ms;
	for (;;) {
		struct pollsd p = { s, events, 0 };

		pthread_mutex_lock(&g_ios);
		int r = net_poll(&p, 1, 0);

		pthread_mutex_unlock(&g_ios);
		if (r > 0 &&
		    (p.revents & (events | POLLERR | POLLHUP | POLLNVAL)))
			return 1;
		if ((events & POLLIN) && ok(s) && g_s[s].nheld)
			return 1;
		if (now_ms() >= end)
			return 0;
		usleep(2000);
	}
}

int ni_socket(int domain, int type, int protocol)
{
	/* IOS takes 0. */
	(void)protocol;
	pthread_mutex_lock(&g_ios);
	int s = net_socket((u32)domain, (u32)type, 0);

	if (s >= 0)
		net_fcntl(s, F_SETFL, IOS_O_NONBLOCK);
	pthread_mutex_unlock(&g_ios);
	if (s < 0)
		return fail("socket", s);
	if (s < SOCKS) {
		memset(&g_s[s], 0, sizeof(g_s[s]));
		g_s[s].used = 1;
	}
	return s;
}

int ni_close(int s)
{
	if (ok(s)) {
		free(g_s[s].held);
		g_s[s].held = NULL;
		g_s[s].nheld = g_s[s].cap = 0;
		g_s[s].used = 0;
	}
	pthread_mutex_lock(&g_ios);
	int r = net_close(s);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("close", r) : 0;
}

int ni_bind(int s, const struct sockaddr *a, socklen_t len)
{
	pthread_mutex_lock(&g_ios);
	int r = net_bind(s, (struct sockaddr *)a, len);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("bind", r) : 0;
}

int ni_listen(int s, int backlog)
{
	pthread_mutex_lock(&g_ios);
	int r = net_listen(s, (u32)backlog);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("listen", r) : 0;
}

int ni_accept(int s, struct sockaddr *a, socklen_t *len)
{
	for (;;) {
		struct sockaddr_in peer;
		socklen_t pl = sizeof(peer);

		memset(&peer, 0, sizeof(peer));
		pthread_mutex_lock(&g_ios);
		int c = net_accept(s, (struct sockaddr *)&peer, &pl);

		if (c >= 0)
			net_fcntl(c, F_SETFL, IOS_O_NONBLOCK);
		pthread_mutex_unlock(&g_ios);
		if (c >= 0) {
			if (c < SOCKS) {
				memset(&g_s[c], 0, sizeof(g_s[c]));
				g_s[c].used = 1, g_s[c].has_peer = 1,
				g_s[c].peer = peer;
			}
			if (a && len) {
				socklen_t n = *len < pl ? *len : pl;

				memcpy(a, &peer, n);
				*len = pl;
			}
			return c;
		}
		if (ios_errno(-c) != EAGAIN || (ok(s) && g_s[s].nonblock))
			return fail("accept", c);
		wait_ready(s, POLLIN, -1);
	}
}

int ni_connect(int s, const struct sockaddr *a, socklen_t len)
{
	if (ok(s) && a && len >= sizeof(struct sockaddr_in)) {
		memcpy(&g_s[s].peer, a, sizeof(g_s[s].peer));
		g_s[s].has_peer = 1;
	}
	for (;;) {
		pthread_mutex_lock(&g_ios);
		int r = net_connect(s, (struct sockaddr *)a, len);

		pthread_mutex_unlock(&g_ios);
		if (r >= 0)
			return 0;
		int e = ios_errno(-r);

		if (e == EISCONN)
			return 0;
		if (e != EINPROGRESS && e != EALREADY && e != EAGAIN) {
			if (ok(s))
				g_s[s].has_peer = 0;
			return fail("connect", r);
		}
		if (ok(s) && g_s[s].nonblock) {
			errno = EINPROGRESS;
			return -1;
		}
		wait_ready(s, POLLOUT, -1);
	}
}

/* How long a blocking call on s may wait for events, -1 for ever. */
static int timeout_of(int s, unsigned int events)
{
	int ms = !ok(s) ? 0 : (events & POLLIN) ? g_s[s].rcv_ms : g_s[s].snd_ms;

	return ms > 0 ? ms : -1;
}

static int blocking(int s, int flags)
{
	return !(flags & MSG_DONTWAIT) && !(ok(s) && g_s[s].nonblock);
}

ssize_t ni_send(int s, const void *buf, size_t n, int flags)
{
	for (;;) {
		pthread_mutex_lock(&g_ios);
		int r = net_send(s, buf, (s32)n, (u32)(flags & ~MSG_DONTWAIT));

		pthread_mutex_unlock(&g_ios);
		if (r >= 0)
			return r;
		if (ios_errno(-r) != EAGAIN || !blocking(s, flags))
			return fail("send", r);
		if (!wait_ready(s, POLLOUT, timeout_of(s, POLLOUT))) {
			errno = EAGAIN;
			return -1;
		}
	}
}

ssize_t ni_recv(int s, void *buf, size_t n, int flags)
{
	if (ok(s) && (flags & MSG_PEEK)) {
		/* Peek: top up what is held from IOS, give it back, keep it. */
		size_t want = n > 0x10000 ? 0x10000 : n;

		if (g_s[s].nheld < want) {
			if (g_s[s].cap < want) {
				unsigned char *p = (unsigned char *)realloc(
					g_s[s].held, want);
				if (!p) {
					errno = ENOMEM;
					return -1;
				}
				g_s[s].held = p;
				g_s[s].cap = want;
			}
			for (;;) {
				pthread_mutex_lock(&g_ios);
				int r = net_recv(s, g_s[s].held + g_s[s].nheld,
						 (s32)(want - g_s[s].nheld), 0);
				pthread_mutex_unlock(&g_ios);
				if (r > 0)
					g_s[s].nheld += (size_t)r;
				if (r == 0 && !g_s[s].nheld)
					return 0;
				if (r < 0 && !g_s[s].nheld) {
					if (ios_errno(-r) != EAGAIN ||
					    !blocking(s, flags))
						return fail("recv (peek)", r);
					if (!wait_ready(s, POLLIN,
							timeout_of(s,
								   POLLIN))) {
						errno = EAGAIN;
						return -1;
					}
					continue;
				}
				break;
			}
		}
		size_t k = g_s[s].nheld < n ? g_s[s].nheld : n;

		memcpy(buf, g_s[s].held, k);
		return (ssize_t)k;
	}
	if (ok(s) && g_s[s].nheld) {
		size_t k = g_s[s].nheld < n ? g_s[s].nheld : n;

		memcpy(buf, g_s[s].held, k);
		memmove(g_s[s].held, g_s[s].held + k, g_s[s].nheld - k);
		g_s[s].nheld -= k;
		return (ssize_t)k;
	}
	for (;;) {
		pthread_mutex_lock(&g_ios);
		int r = net_recv(s, buf, (s32)n, (u32)(flags & ~MSG_DONTWAIT));

		pthread_mutex_unlock(&g_ios);
		if (r >= 0)
			return r;
		if (ios_errno(-r) != EAGAIN || !blocking(s, flags))
			return fail("recv", r);
		if (!wait_ready(s, POLLIN, timeout_of(s, POLLIN))) {
			errno = EAGAIN;
			return -1;
		}
	}
}

ssize_t ni_sendto(int s, const void *buf, size_t n, int flags,
		  const struct sockaddr *a, socklen_t len)
{
	/*
	 * IOS's address is 8 bytes (no sin_zero), and libogc's net_sendto
	 * passes tolen as is. A console's IOS drops a 16-byte one, which is
	 * what the game sends; Dolphin takes it. net_connect and net_bind
	 * shorten it themselves.
	 */
	struct sockaddr_in to;

	if (a && len >= 8) {
		memset(&to, 0, sizeof(to));
		memcpy(&to, a, 8);
		to.sin_len = 8;
		a = (const struct sockaddr *)&to;
		len = 8;
	}
	for (;;) {
		pthread_mutex_lock(&g_ios);
		int r = net_sendto(s, buf, (s32)n, (u32)(flags & ~MSG_DONTWAIT),
				   (struct sockaddr *)a, len);
		pthread_mutex_unlock(&g_ios);
		if (r >= 0)
			return r;
		if (ios_errno(-r) != EAGAIN || !blocking(s, flags))
			return fail("sendto", r);
		if (!wait_ready(s, POLLOUT, timeout_of(s, POLLOUT))) {
			errno = EAGAIN;
			return -1;
		}
	}
}

ssize_t ni_recvfrom(int s, void *buf, size_t n, int flags, struct sockaddr *a,
		    socklen_t *len)
{
	for (;;) {
		/* IOS gives an 8-byte address. The caller gets a whole one. */
		struct sockaddr_in from;

		memset(&from, 0, sizeof(from));
		from.sin_len = 8;
		socklen_t l = 8;

		pthread_mutex_lock(&g_ios);
		int r = net_recvfrom(s, buf, (s32)n,
				     (u32)(flags & ~MSG_DONTWAIT),
				     a && len ? (struct sockaddr *)&from : NULL,
				     a && len ? &l : NULL);
		pthread_mutex_unlock(&g_ios);
		if (r >= 0) {
			if (a && len) {
				from.sin_len = sizeof(from);
				socklen_t k = *len < sizeof(from) ?
						      *len :
						      (socklen_t)sizeof(from);
				memcpy(a, &from, k);
				*len = sizeof(from);
			}
			return r;
		}
		if (ios_errno(-r) != EAGAIN || !blocking(s, flags))
			return fail("recvfrom", r);
		if (!wait_ready(s, POLLIN, timeout_of(s, POLLIN))) {
			errno = EAGAIN;
			return -1;
		}
	}
}

int ni_shutdown(int s, int how)
{
	pthread_mutex_lock(&g_ios);
	int r = net_shutdown(s, (u32)how);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("shutdown", r) : 0;
}

/* IOS is polled without waiting. The wait sleeps here, so no call blocks. */
int ni_poll(struct pollfd *p, nfds_t n, int timeout)
{
	struct pollsd q[64];

	if (n > 64) {
		errno = EINVAL;
		return -1;
	}
	for (nfds_t i = 0; i < n; ++i)
		q[i].socket = p[i].fd,
		q[i].events = (u32)(unsigned short)p[i].events,
		q[i].revents = 0;
	uint64_t end = timeout < 0 ? UINT64_MAX : now_ms() + (uint64_t)timeout;

	for (;;) {
		int r = 0;

		if (n) {
			pthread_mutex_lock(&g_ios);
			r = net_poll(q, (s32)n, 0);
			pthread_mutex_unlock(&g_ios);
		}
		if (r < 0)
			return fail("poll", r);
		/* What a peek holds is there to read. */
		int held = 0;

		for (nfds_t i = 0; i < n; ++i)
			if ((p[i].events & POLLIN) && ok(p[i].fd) &&
			    g_s[p[i].fd].nheld) {
				q[i].revents |= POLLIN;
				held = 1;
			}
		if (r > 0 || held || now_ms() >= end) {
			int got = 0;

			for (nfds_t i = 0; i < n; ++i) {
				p[i].revents =
					(short)(q[i].revents &
						((unsigned short)p[i].events |
						 POLLERR | POLLHUP | POLLNVAL));
				got += p[i].revents != 0;
			}
			return got;
		}
		usleep(2000);
	}
}

int ni_select(int nfds, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv)
{
	struct pollfd p[64];
	int n = 0;

	for (int fd = 0; fd < nfds && fd < FD_SETSIZE && n < 64; ++fd) {
		short ev = (short)((rd && FD_ISSET(fd, rd) ? POLLIN : 0) |
				   (wr && FD_ISSET(fd, wr) ? POLLOUT : 0));
		if (ev || (ex && FD_ISSET(fd, ex))) {
			p[n].fd = fd;
			p[n].events = ev;
			p[n].revents = 0;
			++n;
		}
	}
	int timeout = tv ? (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000) : -1;
	int r = ni_poll(p, (nfds_t)n, timeout);

	if (r < 0)
		return -1;
	if (rd)
		FD_ZERO(rd);
	if (wr)
		FD_ZERO(wr);
	if (ex)
		FD_ZERO(ex);
	int got = 0;

	for (int i = 0; i < n; ++i) {
		short re = p[i].revents;

		if (rd && (p[i].events & POLLIN) &&
		    (re & (POLLIN | POLLHUP | POLLERR))) {
			FD_SET(p[i].fd, rd);
			++got;
		}
		if (wr && (p[i].events & POLLOUT) &&
		    (re & (POLLOUT | POLLERR))) {
			FD_SET(p[i].fd, wr);
			++got;
		}
		if (ex && (re & POLLERR)) {
			FD_SET(p[i].fd, ex);
			++got;
		}
	}
	return got;
}

/* The blocking mode is kept here. Every IOS socket stays non-blocking. */
int ni_fcntl(int s, int cmd, ...)
{
	va_list ap;

	va_start(ap, cmd);
	int arg = va_arg(ap, int);

	va_end(ap);
	if (cmd == F_GETFL)
		return ok(s) && g_s[s].nonblock ? O_NONBLOCK : 0;
	if (cmd == F_SETFL) {
		if (ok(s))
			g_s[s].nonblock = (arg & O_NONBLOCK) != 0;
		return 0;
	}
	return 0;
}

int ni_ioctl(int s, unsigned long req, ...)
{
	va_list ap;

	va_start(ap, req);
	void *arg = va_arg(ap, void *);

	va_end(ap);
	if (req == FIONBIO && arg) {
		if (ok(s))
			g_s[s].nonblock = *(int *)arg != 0;
		return 0;
	}
	/* No FIONREAD: ws2.c then peeks. */
	errno = EINVAL;
	return -1;
}

int ni_setsockopt(int s, int level, int name, const void *v, socklen_t len)
{
	/* IOS refuses a 64 KB SO_RCVBUF. The timeouts are the waits here. */
	if (level == SOL_SOCKET && (name == SO_RCVBUF || name == SO_SNDBUF))
		return 0;
	if (level == SOL_SOCKET &&
	    (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
		const struct timeval *tv = (const struct timeval *)v;
		int ms = 0;

		if (tv && len >= sizeof(*tv))
			ms = (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000);
		if (ok(s) && name == SO_RCVTIMEO)
			g_s[s].rcv_ms = ms;
		else if (ok(s))
			g_s[s].snd_ms = ms;
		return 0;
	}
	pthread_mutex_lock(&g_ios);
	int r = net_setsockopt(s, (u32)level, (u32)name, v, len);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("setsockopt", r) : 0;
}

int ni_getsockopt(int s, int level, int name, void *v, socklen_t *len)
{
	pthread_mutex_lock(&g_ios);
	int r = net_getsockopt(s, (u32)level, (u32)name, v, len);

	pthread_mutex_unlock(&g_ios);
	if (r < 0 && level == SOL_SOCKET && name == SO_ERROR && v && len &&
	    *len >= sizeof(int)) {
		*(int *)v = 0;
		return 0;
	}
	return r < 0 ? fail("getsockopt", r) : 0;
}

int ni_getpeername(int s, struct sockaddr *a, socklen_t *len)
{
	if (!ok(s) || !g_s[s].has_peer || !a || !len) {
		errno = ENOTCONN;
		return -1;
	}
	socklen_t n = *len < sizeof(g_s[s].peer) ?
			      *len :
			      (socklen_t)sizeof(g_s[s].peer);
	memcpy(a, &g_s[s].peer, n);
	*len = sizeof(g_s[s].peer);
	return 0;
}

int ni_getsockname(int s, struct sockaddr *a, socklen_t *len)
{
	pthread_mutex_lock(&g_ios);
	int r = net_getsockname(s, a, len);

	pthread_mutex_unlock(&g_ios);
	return r < 0 ? fail("getsockname", r) : 0;
}

/*
 * Names are looked up once a run. IOS's gethostbyname blocks while holding
 * the lock every other socket call waits for. IPv4, the first address.
 */
#define DNS_CACHE 16
static struct {
	char name[64];
	struct in_addr addr;
} g_dns[DNS_CACHE];
static unsigned int g_ndns;
static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;

/* The one IPv4 address in the static hostent the caller gets. */
static struct hostent *one_host(char *name, struct in_addr a)
{
	static struct hostent h;
	static struct in_addr addr;
	static char *list[2];

	addr = a;
	list[0] = (char *)&addr;
	list[1] = NULL;
	h.h_name = name;
	h.h_aliases = NULL;
	h.h_addrtype = AF_INET;
	h.h_length = 4;
	h.h_addr_list = list;
	return &h;
}

/* A console's IOS does not resolve a dotted address. */
static struct hostent *dotted_host(const char *name)
{
	static char dotted[16];
	unsigned int v[4];
	struct in_addr a;
	unsigned char *b = (unsigned char *)&a;
	char tail;

	if (sscanf(name, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &tail) !=
		    4 ||
	    v[0] > 255 || v[1] > 255 || v[2] > 255 || v[3] > 255)
		return NULL;
	for (int i = 0; i < 4; ++i)
		b[i] = (unsigned char)v[i];
	snprintf(dotted, sizeof(dotted), "%u.%u.%u.%u", v[0], v[1], v[2], v[3]);
	return one_host(dotted, a);
}

struct hostent *ni_gethostbyname(const char *name)
{
	struct hostent *r;

	if (!name)
		return NULL;
	pthread_mutex_lock(&g_dns_lock);
	r = dotted_host(name);
	for (unsigned int i = 0; !r && i < g_ndns; ++i)
		if (!strcmp(g_dns[i].name, name))
			r = one_host(g_dns[i].name, g_dns[i].addr);
	if (r) {
		pthread_mutex_unlock(&g_dns_lock);
		return r;
	}
	pthread_mutex_lock(&g_ios);
	r = net_gethostbyname(name);
	pthread_mutex_unlock(&g_ios);
	if (r && r->h_addrtype == AF_INET && r->h_addr_list &&
	    r->h_addr_list[0] && strlen(name) < sizeof(g_dns[0].name)) {
		unsigned int i = g_ndns < DNS_CACHE ?
					 g_ndns++ :
					 (unsigned int)(name[0] % DNS_CACHE);

		snprintf(g_dns[i].name, sizeof(g_dns[i].name), "%s", name);
		memcpy(&g_dns[i].addr, r->h_addr_list[0], 4);
	}
	pthread_mutex_unlock(&g_dns_lock);
	return r;
}

int ni_inet_pton(int af, const char *src, void *dst)
{
	if (af != AF_INET) {
		errno = EAFNOSUPPORT;
		return -1;
	}
	unsigned int v[4];
	char tail;

	if (sscanf(src, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &tail) !=
		    4 ||
	    v[0] > 255 || v[1] > 255 || v[2] > 255 || v[3] > 255)
		return 0;
	unsigned char *b = (unsigned char *)dst;

	for (int i = 0; i < 4; ++i)
		b[i] = (unsigned char)v[i];
	return 1;
}

/* IPv4 only: a dotted address, else IOS's gethostbyname. */
int ni_getaddrinfo(const char *node, const char *service,
		   const struct addrinfo *hints, struct addrinfo **res)
{
	if (!res)
		return EAI_FAIL;
	*res = NULL;
	struct in_addr a;

	if (!node)
		a.s_addr = htonl((hints && (hints->ai_flags & AI_PASSIVE)) ?
					 INADDR_ANY :
					 INADDR_LOOPBACK);
	else if (ni_inet_pton(AF_INET, node, &a) != 1) {
		struct hostent *h = ni_gethostbyname(node);

		if (!h || h->h_addrtype != AF_INET || !h->h_addr_list ||
		    !h->h_addr_list[0])
			return EAI_NONAME;
		memcpy(&a, h->h_addr_list[0], sizeof(a));
	}
	struct {
		struct addrinfo ai;
		struct sockaddr_in sin;
	} *r = calloc(1, sizeof(*r));
	if (!r)
		return EAI_MEMORY;
	r->sin.sin_family = AF_INET;
	r->sin.sin_addr = a;
	r->sin.sin_port =
		htons(service ? (uint16_t)strtoul(service, NULL, 10) : 0);
	r->ai.ai_family = AF_INET;
	r->ai.ai_socktype = hints ? hints->ai_socktype : 0;
	r->ai.ai_protocol = hints ? hints->ai_protocol : 0;
	r->ai.ai_addrlen = sizeof(r->sin);
	r->ai.ai_addr = (struct sockaddr *)&r->sin;
	*res = &r->ai;
	return 0;
}

/* The address is in the same allocation. */
void ni_freeaddrinfo(struct addrinfo *ai)
{
	free(ai);
}

int ni_gethostname(char *name, size_t len)
{
	if (!name || len < 4) {
		errno = EINVAL;
		return -1;
	}
	strcpy(name, "wii");
	return 0;
}
