/*
 * BSD sockets on the Wii, over IOS's own (libogc's net_* calls).
 * runtime/portable/winapi/ws2.c and host/signin/lsb_login.c include this
 * after the system headers, and the macros send their socket calls to
 * net_wii.c.
 *
 * IOS answers one socket call at a time and fails concurrent blocking
 * ones. So every IOS socket is non-blocking, every IOS call is made under
 * one lock, and a call that should block waits here, asking again between
 * short sleeps. Options IOS refuses (buffer sizes, timeouts) are accepted
 * and dropped. libogc has no getpeername (connect and accept keep the peer)
 * and no FIONREAD (ws2.c then peeks).
 */
#pragma once

#include <netdb.h>
#include <poll.h>
#include <stddef.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>

int ni_socket(int domain, int type, int protocol);
int ni_close(int s);
int ni_bind(int s, const struct sockaddr *a, socklen_t len);
int ni_listen(int s, int backlog);
int ni_accept(int s, struct sockaddr *a, socklen_t *len);
int ni_connect(int s, const struct sockaddr *a, socklen_t len);
ssize_t ni_send(int s, const void *buf, size_t n, int flags);
ssize_t ni_recv(int s, void *buf, size_t n, int flags);
ssize_t ni_sendto(int s, const void *buf, size_t n, int flags,
		  const struct sockaddr *a, socklen_t len);
ssize_t ni_recvfrom(int s, void *buf, size_t n, int flags, struct sockaddr *a,
		    socklen_t *len);
int ni_shutdown(int s, int how);
int ni_select(int nfds, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv);
int ni_poll(struct pollfd *p, nfds_t n, int timeout);
int ni_fcntl(int s, int cmd, ...);
int ni_ioctl(int s, unsigned long req, ...);
int ni_setsockopt(int s, int level, int name, const void *v, socklen_t len);
int ni_getsockopt(int s, int level, int name, void *v, socklen_t *len);
int ni_getpeername(int s, struct sockaddr *a, socklen_t *len);
int ni_getsockname(int s, struct sockaddr *a, socklen_t *len);
int ni_getaddrinfo(const char *node, const char *service,
		   const struct addrinfo *hints, struct addrinfo **res);
void ni_freeaddrinfo(struct addrinfo *ai);
struct hostent *ni_gethostbyname(const char *name);
int ni_inet_pton(int af, const char *src, void *dst);
int ni_gethostname(char *name, size_t len);

/* net_wii.c itself calls IOS's net_*. */
#if !defined(NI_IMPL)
#define socket ni_socket
#define bind ni_bind
#define listen ni_listen
#define accept ni_accept
#define connect ni_connect
#define send ni_send
#define recv ni_recv
#define sendto ni_sendto
#define recvfrom ni_recvfrom
#define shutdown ni_shutdown
#define select ni_select
#define poll ni_poll
#define fcntl ni_fcntl
#define ioctl ni_ioctl
#define setsockopt ni_setsockopt
#define getsockopt ni_getsockopt
#define getpeername ni_getpeername
#define getsockname ni_getsockname
#define getaddrinfo ni_getaddrinfo
#define freeaddrinfo ni_freeaddrinfo
#define gethostbyname ni_gethostbyname
#define inet_pton ni_inet_pton
#define gethostname ni_gethostname
#endif
