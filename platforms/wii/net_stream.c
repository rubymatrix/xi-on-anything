/*
 * The run's log and files over TCP to tools/wii_net_run.py. See net_stream.h.
 */
#include "net_stream.h"
#include "net_ring.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__wii__)
#include <errno.h>
#include <fcntl.h>
#include <gccore.h>
#include <network.h>
#include <poll.h>
#include <ogc/lwp_watchdog.h>
#include <pthread.h>
#include <unistd.h>

/*
 * IOS answers one socket call at a time, and a call that blocks holds up all
 * the others. So the stream never blocks: its sockets are non-blocking and
 * accept is polled. It also skips the game's IOS lock and polls slowly, since
 * each call is a round trip to IOS that the game would wait behind.
 */

/* The game's IOS lock. Defined here because every Wii program links this. */
pthread_mutex_t xi_ios_lock = PTHREAD_MUTEX_INITIALIZER;
#define IOS(call) (call)

/* One FFXI_GX_TRACE frame is about 170 KB of lines. */
#define RING (256u * 1024u)
/* Paging from the SD card can hold IOS for seconds. */
#define STALL_MS 10000u
/* IOS's non-blocking flag for net_fcntl, not newlib's O_NONBLOCK. */
#define IOS_O_NONBLOCK 4

static mutex_t g_lock;
/*
 * Lines waiting to be sent. The buffer comes from the heap (MEM2) at open,
 * since MEM1 has no room for it beside GX's FIFO.
 */
static struct XiNetRing g_ring = { NULL, RING, 0, 0, 0 };
/*
 * FFXI_WII_STREAMOLD=1 drops unsent ring bytes and files at a broken
 * connection instead of keeping them (net_ring.h). Read at open from the
 * arguments, because the stream opens before main_wii.c copies them into the
 * environment.
 */
static int g_tail_old;
static int g_close_ack;
static struct XiNetFiles g_files;
static char g_spec[96], g_name[48];
static lwp_t g_thread = LWP_THREAD_NULL;

/* Flags shared between the stream's thread and the program's threads. */
static int g_open, g_closing, g_done, g_quit;
/*
 * Set once the stream's thread has made its last IOS call. The exit waits for
 * it: an IOS call still running when the program jumps back to the loader
 * leaves the console on a black screen.
 */
static int g_out;

static inline int flag(const int *f)
{
	return __atomic_load_n(f, __ATOMIC_RELAXED);
}

static inline void flag_set(int *f, int v)
{
	__atomic_store_n(f, v, __ATOMIC_RELAXED);
}

#if defined(XI_LAUNCHER_APP)
/*
 * The launcher closes its stream without END when it starts the game, whose
 * own stream carries on the same run.
 */
static int g_handoff;
#define STREAM_HANDOFF flag(&g_handoff)
#else
#define STREAM_HANDOFF 0
#endif

static int close_without_retry(void)
{
	return flag(&g_closing) && (!g_close_ack || STREAM_HANDOFF);
}

static void (*g_quit_fn)(void);
static struct XiNetStreamStats g_st;
static uint8_t g_stack[64 * 1024] __attribute__((aligned(32)));
/* The last step that failed, and how often: xi_net_stream_why. */
static char g_why[96];
static uint32_t g_fails;

static uint32_t now_ms(void)
{
	return (uint32_t)ticks_to_millisecs(gettime());
}

/*
 * libogc's net_init is not used: it sleeps until net_init_async's callback
 * wakes it, and a callback that comes first (IOS answers fast once the
 * Homebrew Channel has used the network) leaves it asleep for ever. Polling
 * net_get_status avoids that race.
 */
int xi_wii_net_up(uint32_t timeout_ms)
{
	uint32_t t0 = now_ms();
	int r = -1;

	for (;;) {
		/* 0: started or already up. -EBUSY: under way. */
		r = net_init_async(NULL, NULL);
		if (r == 0 || r == -EBUSY) {
			r = net_get_status();
			while (r == -EBUSY && now_ms() - t0 < timeout_ms) {
				usleep(50000);
				r = net_get_status();
			}
			if (r >= 0)
				return 0;
		}
		if (now_ms() - t0 >= timeout_ms)
			return r < 0 ? r : -1;
		usleep(1000000);
	}
}

/*
 * From app_wii.c. Weak, so programs without it still link: they log failures
 * nowhere and read settings from the environment only.
 */
void xi_wii_card_note(const char *line) __attribute__((weak));
const char *xi_wii_arg(const char *key) __attribute__((weak));

static void note(const char *step, int r)
{
	++g_fails;
	snprintf(g_why, sizeof(g_why), "%s gave %d (%u failures)", step, r,
		 (unsigned int)g_fails);
	/* The first few, then now and then. */
	if (xi_wii_card_note && (g_fails <= 5 || g_fails % 50 == 0)) {
		char line[128];

		snprintf(line, sizeof(line), "log stream: %s", g_why);
		SYS_Report("%s\n", line);
		xi_wii_card_note(line);
	}
}

/*
 * Sends all of buf (1), or returns 0 when the connection broke or stalled.
 * Sends only when net_poll says the socket has room, at most 4 KB at a time.
 * A console's IOS can queue part of a send and still answer -EAGAIN, so a
 * blind retry would send those bytes twice. Dolphin does not do this.
 */
static int send_all(int s, const void *buf, uint32_t n)
{
	const char *p = (const char *)buf;
	uint32_t last = now_ms();

	while (n) {
		/* The exit is under way: no more IOS calls. */
		if (flag(&g_done))
			return 0;
		struct pollsd ps = { s, POLLOUT, 0 };
		int ready = IOS(net_poll(&ps, 1, 0));

		if (ready < 0 ||
		    (ready > 0 &&
		     (ps.revents & (POLLERR | POLLHUP | POLLNVAL))))
			return 0;
		int r = -EAGAIN;

		if (ready > 0 && (ps.revents & POLLOUT))
			r = IOS(net_send(s, p, (int)(n > 4096 ? 4096 : n), 0));
		if (r > 0) {
			p += r;
			n -= (uint32_t)r;
			g_st.bytes_sent += (uint32_t)r;
			last = now_ms();
		} else if (r == -EAGAIN || r == 0) {
			/* When closing, the exit is waiting: give up sooner. */
			if (now_ms() - last >
			    (flag(&g_closing) ? 1000u : STALL_MS))
				return 0;
			usleep(2000);
		} else
			return 0;
	}
	return 1;
}

/*
 * After HELLO, everything goes as records (net_ring.h). A console's IOS
 * sometimes sends a socket's bytes twice, so the listener keeps a record only
 * when its checksum holds and its offset is the next one it wants.
 * g_offset counts the stream's bytes from the run's start, across connections.
 */
static uint32_t g_offset;

/*
 * Sends a record in one send, retrying the whole record until one send takes
 * all of it. IOS may queue part of a send and still fail it, so a retry can
 * send a copy or a cut-off record. The listener drops both by checksum or
 * offset.
 */
static int send_record(int s, const uint8_t *rec, uint32_t n)
{
	uint32_t last = now_ms();

	for (;;) {
		if (flag(&g_done))
			return 0;
		struct pollsd ps = { s, POLLOUT, 0 };
		int ready = IOS(net_poll(&ps, 1, 0));

		if (ready < 0 ||
		    (ready > 0 &&
		     (ps.revents & (POLLERR | POLLHUP | POLLNVAL))))
			return 0;
		int r = ready > 0 && (ps.revents & POLLOUT) ?
				IOS(net_send(s, rec, (int)n, 0)) :
				-EAGAIN;
		if (r == (int)n) {
			g_st.bytes_sent += n;
			return 1;
		}
		if (r < 0 && r != -EAGAIN)
			return 0;
		if (now_ms() - last > (flag(&g_closing) ? 1000u : STALL_MS))
			return 0;
		usleep(2000);
	}
}

/* net_ring.h's hooks: send a record, and take or drop the stream's lock. */
static int io_send(void *ctx, const uint8_t *rec, uint32_t n)
{
	return send_record((int)(intptr_t)ctx, rec, n);
}
static void io_lock(void *ctx, int on)
{
	(void)ctx;
	if (on)
		LWP_MutexLock(g_lock);
	else
		LWP_MutexUnlock(g_lock);
}

static int send_records(int s, const void *buf, uint32_t n)
{
	static uint8_t rec[XI_NET_REC_HEAD + XI_NET_REC_MAX];
	const char *p = (const char *)buf;

	while (n) {
		uint32_t len = n > XI_NET_REC_MAX ? XI_NET_REC_MAX : n;

		if (!send_record(s, rec, xi_net_record(rec, g_offset, p, len)))
			return 0;
		g_offset += len;
		p += len;
		n -= len;
	}
	return 1;
}

static int open_socket(void)
{
	char host[80];
	int port = 0;
	int listen_mode = strncmp(g_spec, "listen:", 7) == 0;

	if (listen_mode) {
		port = atoi(g_spec + 7);
		host[0] = 0;
	} else {
		const char *colon = strrchr(g_spec, ':');

		if (!colon || colon - g_spec >= (int)sizeof(host))
			return -1;
		memcpy(host, g_spec, (size_t)(colon - g_spec));
		host[colon - g_spec] = 0;
		port = atoi(colon + 1);
	}
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((u16)port);
	if (listen_mode) {
		static int ls = -1;

		if (ls < 0) {
			ls = IOS(net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP));
			a.sin_addr.s_addr = INADDR_ANY;
			if (ls < 0 ||
			    IOS(net_bind(ls, (struct sockaddr *)&a,
					 sizeof(a))) < 0 ||
			    IOS(net_listen(ls, 1)) < 0 ||
			    IOS(net_fcntl(ls, F_SETFL, IOS_O_NONBLOCK)) < 0) {
				if (ls >= 0)
					IOS(net_close(ls));
				ls = -1;
				return -1;
			}
		}
		/* A blocking accept would hold IOS for every other call. */
		for (;;) {
			socklen_t len = sizeof(a);
			int c = IOS(
				net_accept(ls, (struct sockaddr *)&a, &len));
			if (c >= 0)
				return c;
			if (flag(&g_done) || close_without_retry())
				return -1;
			usleep(50000);
		}
	}
	unsigned int v[4];
	char tail;

	if (sscanf(host, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &tail) ==
		    4 &&
	    v[0] < 256 && v[1] < 256 && v[2] < 256 && v[3] < 256)
		/* A console's IOS cannot resolve a dotted address. */
		a.sin_addr.s_addr =
			htonl(v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]);
	else {
		struct hostent *he = IOS(net_gethostbyname(host));

		if (!he || !he->h_addr_list || !he->h_addr_list[0])
			return -1;
		memcpy(&a.sin_addr, he->h_addr_list[0], sizeof(a.sin_addr));
	}
	int s = IOS(net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP));

	if (s < 0) {
		note("socket", s);
		return -1;
	}
	/*
	 * Connect without blocking. IOS reports progress by answering the same
	 * call again (EINPROGRESS, EALREADY, then EISCONN), not through poll.
	 */
	IOS(net_fcntl(s, F_SETFL, IOS_O_NONBLOCK));
	/* IOS's size of an IPv4 address. */
	a.sin_len = 8;
	u64 start = gettime();

	for (;;) {
		int r = IOS(net_connect(s, (struct sockaddr *)&a, 8));

		/* -30: the same result in IOS's numbers, if not translated. */
		if (r >= 0 || r == -EISCONN || r == -30)
			return s;
		if (ticks_to_millisecs(diff_ticks(start, gettime())) >= 5000 ||
		    flag(&g_done) || close_without_retry()) {
			note("connect", r);
			IOS(net_close(s));
			return -1;
		}
		/* Each IOS call takes milliseconds that the game waits on. */
		usleep(100000);
	}
}

/* Reads "QUIT" from the PC without blocking. */
static void poll_quit(int s)
{
	char buf[64];
	int r = IOS(net_recv(s, buf, sizeof(buf) - 1, 0));

	if (r > 0) {
		buf[r] = 0;
		if (strstr(buf, "QUIT"))
			flag_set(&g_quit, 1);
	}
}

/*
 * Wait within the existing flush budget for the listener to parse END. IOS
 * accepting the send does not mean the last record reached the listener.
 */
static void wait_close_ack(int s)
{
	static const char ack[] = "ACK\n";
	unsigned int matched = 0;

	for (uint32_t start = now_ms();
	     !flag(&g_done) && now_ms() - start < 1000;) {
		char buf[32];
		int n = IOS(net_recv(s, buf, sizeof(buf), 0));

		if (n <= 0 && n != -EAGAIN)
			return;
		for (int i = 0; i < n; ++i) {
			matched = buf[i] == ack[matched] ? matched + 1 :
							   (buf[i] == ack[0]);
			if (matched == sizeof(ack) - 1)
				return;
		}
		usleep(10000);
	}
}

static int send_file(int s, const char *path, const char *name, uint32_t *spent)
{
	static char chunk[8192];
	struct XiNetRingIo io = { io_send, io_lock, (void *)(intptr_t)s };
	int ok = xi_net_file_send(path, name, &g_offset, chunk, sizeof(chunk),
				  g_tail_old, &io, spent);
	if (ok)
		++g_st.files_sent;
	return ok;
}

static void *stream_body(void);

static void *stream_main(void *arg)
{
	(void)arg;
	void *r = stream_body();

	flag_set(&g_out, 1);
	return r;
}

static void *stream_body(void)
{
	int up = xi_wii_net_up(60000);

	if (up < 0)
		note("the network", up);
	while (!flag(&g_done)) {
		int s = open_socket();

		if (s < 0) {
			if (close_without_retry())
				break;
			if (flag(&g_closing))
				usleep(100000);
			/* Try again in 2 s. */
			for (int i = 0;
			     i < 20 && !flag(&g_closing) && !flag(&g_done); ++i)
				usleep(100000);
			continue;
		}
		IOS(net_fcntl(s, F_SETFL, IOS_O_NONBLOCK));
		++g_st.connects;
		char hello[96];
		/* WLNET2: records follow the HELLO line. */
		int n = snprintf(hello, sizeof(hello), "HELLO WLNET2 %s\n",
				 g_name);
		int ok = send_all(s, hello, (uint32_t)n);

		while (ok) {
			/* The lines first, then a file, then QUIT and close. */
			LWP_MutexLock(g_lock);
			uint32_t head = g_ring.head;
			uint32_t tail = g_ring.tail;

			LWP_MutexUnlock(g_lock);
			if (head != tail) {
				/*
				 * What a failed send leaves in the ring goes on
				 * the next connection, at the same offset.
				 */
				struct XiNetRingIo io = { io_send, io_lock,
							  (void *)(intptr_t)s };
				ok = xi_net_ring_send(&g_ring, head, &g_offset,
						      g_tail_old, &io);
				if (!ok && !g_tail_old) {
					LWP_MutexLock(g_lock);
					g_st.bytes_kept +=
						xi_net_ring_used(&g_ring);
					LWP_MutexUnlock(g_lock);
				}
				continue;
			}
			LWP_MutexLock(g_lock);
			struct XiNetFile file;
			/* When closing, files stay on the card. */
			int have_file = !flag(&g_closing) &&
					xi_net_files_take(&g_files, &file);
			LWP_MutexUnlock(g_lock);
			if (have_file) {
				uint32_t spent[2] = { 0, 0 };

				ok = send_file(s, file.path, file.name, spent);
				if (!ok && !g_tail_old) {
					/*
					 * The file goes again whole on the next
					 * connection. The line names the spent
					 * offsets so the harness can tell that
					 * gap from lost lines.
					 */
					char line[200];

					LWP_MutexLock(g_lock);
					int again = xi_net_files_failed(
						&g_files, &file, 0);
					if (again)
						++g_st.files_resent;
					else
						++g_st.files_dropped;
					snprintf(
						line, sizeof(line),
						"stream: file %s cut, offset %u..%u spent (%s)",
						file.name,
						(unsigned int)spent[0],
						(unsigned int)spent[1],
						again ? "sent again whole on the next connection" :
							"given up");
					if (xi_net_ring_put(&g_ring, line,
							    strlen(line), 0))
						++g_st.lines_sent;
					else
						++g_st.lines_dropped;
					LWP_MutexUnlock(g_lock);
				}
				continue;
			}
			poll_quit(s);
			if (flag(&g_quit)) {
				send_records(s, "END\n", 4);
				IOS(net_close(s));
				flag_set(&g_done, 1);
				if (g_quit_fn)
					g_quit_fn();
				else
					exit(0);
				return NULL;
			}
			if (flag(&g_closing)) {
				/* The next connection retries END. */
				if (!STREAM_HANDOFF &&
				    !send_records(s, "END\n", 4) && g_close_ack)
					break;
				if (!STREAM_HANDOFF && g_close_ack)
					wait_close_ack(s);
				IOS(net_close(s));
				flag_set(&g_done, 1);
				return NULL;
			}
			usleep(100000);
		}
		/* Broken or stalled: reconnect. Unsent lines stay queued. */
		IOS(net_close(s));
	}
	flag_set(&g_done, 1);
	return NULL;
}

int xi_net_stream_open(const char *spec, const char *run_name)
{
	if (flag(&g_open) || !spec || !*spec)
		return 0;
	snprintf(g_spec, sizeof(g_spec), "%s", spec);
	snprintf(g_name, sizeof(g_name), "%s",
		 run_name && *run_name ? run_name : "run");
	for (char *c = g_name; *c; ++c)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
		      (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' ||
		      *c == '-'))
			*c = '_';
	if (!g_ring.buf)
		g_ring.buf = (char *)malloc(RING);
	if (!g_ring.buf)
		return 0;
	{
		const char *old =
			xi_wii_arg ? xi_wii_arg("FFXI_WII_STREAMOLD") : NULL;
		if (!old)
			old = getenv("FFXI_WII_STREAMOLD");
		g_tail_old = old && old[0] == '1';
		const char *ack =
			xi_wii_arg ? xi_wii_arg("FFXI_WII_STREAM_ACK") : NULL;
		if (!ack)
			ack = getenv("FFXI_WII_STREAM_ACK");
		g_close_ack = ack && !strcmp(ack, "1");
	}
	LWP_MutexInit(&g_lock, false);
	flag_set(&g_open, 1);
	if (LWP_CreateThread(&g_thread, stream_main, NULL, g_stack,
			     sizeof(g_stack), 70) < 0) {
		flag_set(&g_open, 0);
		return 0;
	}
	return 1;
}

int xi_net_stream_active(void)
{
	return flag(&g_open) && !flag(&g_done);
}

void xi_net_stream_line(const char *text)
{
	if (!flag(&g_open) || flag(&g_done))
		return;
	static const char *const words[] = { "HELLO", "FILE ", "END", "QUIT" };
	int pad = 0;

	for (unsigned int i = 0; i < sizeof(words) / sizeof(*words); ++i)
		pad |= strncmp(text, words[i], strlen(words[i])) == 0;
	size_t n = strlen(text);

	while (n && (text[n - 1] == '\n' || text[n - 1] == '\r'))
		--n;
	LWP_MutexLock(g_lock);
	if (xi_net_ring_put(&g_ring, text, n, pad))
		++g_st.lines_sent;
	else
		++g_st.lines_dropped;
	LWP_MutexUnlock(g_lock);
}

uint32_t xi_net_stream_room(void)
{
	if (!flag(&g_open) || flag(&g_done))
		return 0;
	LWP_MutexLock(g_lock);
	uint32_t used = xi_net_ring_used(&g_ring);

	LWP_MutexUnlock(g_lock);
	return RING - used - 1u;
}

int xi_net_stream_send_file(const char *path, const char *name)
{
	if (!flag(&g_open) || flag(&g_done))
		return 0;
	LWP_MutexLock(g_lock);
	int ok = xi_net_files_add(&g_files, path, name);

	if (!ok)
		++g_st.files_dropped;
	LWP_MutexUnlock(g_lock);
	return ok;
}

void xi_net_stream_close(uint32_t flush_ms)
{
	if (!flag(&g_open) || flag(&g_done))
		return;
	flag_set(&g_closing, 1);
	for (uint32_t t0 = now_ms();
	     !flag(&g_done) && now_ms() - t0 < flush_ms;)
		usleep(10000);
	flag_set(&g_done, 1);
	/* Wait for the thread to leave IOS before the system shuts down. */
	for (uint32_t t0 = now_ms(); !flag(&g_out) && now_ms() - t0 < 2500;)
		usleep(10000);
}

#if defined(XI_LAUNCHER_APP)
void xi_net_stream_handoff(uint32_t flush_ms)
{
	flag_set(&g_handoff, 1);
	xi_net_stream_close(flush_ms);
}
#endif

int xi_net_stream_quit_requested(void)
{
	return flag(&g_quit);
}
void xi_net_stream_set_quit(void (*fn)(void))
{
	g_quit_fn = fn;
}
void xi_net_stream_stats(struct XiNetStreamStats *s)
{
	*s = g_st;
}
const char *xi_net_stream_why(void)
{
	return g_why[0] ? g_why : "no failure";
}

#else /* Host builds of the Wii code have no stream. */
int xi_net_stream_open(const char *spec, const char *run_name)
{
	(void)spec;
	(void)run_name;
	return 0;
}
int xi_net_stream_active(void)
{
	return 0;
}
void xi_net_stream_line(const char *text)
{
	(void)text;
}
uint32_t xi_net_stream_room(void)
{
	return 0;
}
int xi_net_stream_send_file(const char *path, const char *name)
{
	(void)path;
	(void)name;
	return 0;
}
void xi_net_stream_close(uint32_t flush_ms)
{
	(void)flush_ms;
}
int xi_net_stream_quit_requested(void)
{
	return 0;
}
const char *xi_net_stream_why(void)
{
	return "no stream";
}
int xi_wii_net_up(uint32_t timeout_ms)
{
	(void)timeout_ms;
	return 0;
}
void xi_net_stream_set_quit(void (*fn)(void))
{
	(void)fn;
}
void xi_net_stream_stats(struct XiNetStreamStats *s)
{
	memset(s, 0, sizeof(*s));
}
#endif
