/*
 * SPDX-License-Identifier: MIT
 * The resident loader. A small program, sent once through the Homebrew
 * Channel's wiiload with --program=net:<port>, that takes the game's DOL
 * over the network. It keeps a copy of itself in MEM2 (return_area.h) and
 * puts its own reload stub at 0x80001800 (return_stub.S, go.S). Every way
 * out of the program, its exit, a crash's __reload or the watchdog's jump,
 * then starts this loader again: it reloads IOS, brings the network up with
 * no limit on tries and waits for the next program on the same port.
 *
 * It exists because the Homebrew Channel's network start can fail with no
 * second try, and then nothing reaches the console until someone is at it.
 * The reset button, while this loader waits, puts the Homebrew Channel's
 * stub back and returns to it.
 *
 * The exchange (tools/wii_net_run.py):
 * - The PC sends "PROGRAM <size> <crc32>\n". When the copy kept on the card
 *   (net_program.dol, its CRC-32 checked) is that program, the loader
 *   answers "HAVE\n" and reads it. Otherwise it answers "SEND\n", takes the
 *   bytes, answers "OK\n" and keeps them on the card for the next run.
 * - "LOADER <size> <crc32>\n": this loader's own DOL for the return area,
 *   answered the same way.
 * - "ARGS <size>\n" and the program's arguments, each ended by a 0 ("OK").
 * - "GO\n" ("OK"). The program starts only after GO, so a PC that closes
 *   early, on a failure it saw, leaves the loader waiting again.
 * A connection that says nothing is the PC asking whether the loader is
 * there: it is closed and the wait goes on. The default port is 7779.
 *
 * The program starts with argv[0] sd:/apps/xi-on-anything/boot.dol and the
 * arguments sent.
 */
#include <errno.h>
#include <fat.h>
#include <fcntl.h>
#include <gccore.h>
#include <network.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ogc/lwp_watchdog.h>

/*
 * A DOL's header: seven text and eleven data sections (file offsets,
 * addresses, sizes), the bss and the entry.
 */
struct DolHeader {
	uint32_t off[18], addr[18], size[18];
	uint32_t bss_addr, bss_size, entry;
	uint32_t pad[7];
};

_Static_assert(sizeof(struct DolHeader) == 0x100, "a DOL header is 256 bytes");

#include "return_area.h"
#include "crash_record.h"
#include "../card_log.h"
#include "../net_ring.h"

/* go.S, and return_stub.S: the stub, with go.S's code put right behind it. */
extern const uint8_t xi_go[], xi_go_end[], xi_ret[], xi_ret_end[];
/* go.S runs here: above any program's sections, below MEM1's end. */
#define GO_AT 0x817F0000u
#define GO_ROOM 0x1000u
/*
 * The program's command line, below go.S. libogc's __CheckARGV moves it
 * before main.
 */
#define ARGS_AT 0x817E0000u
#define ARGS_ROOM 0x10000u

#define APP "sd:/apps/xi-on-anything"
#define NET_COPY APP "/net_program.dol"
#define NET_COPY_CRC APP "/net_program.crc"
#define FAIL_NOTE APP "/loader-fail.txt"
/* The program's argv[0]: its working folder is the app's, as from the card. */
#define PROGRAM_PATH APP "/boot.dol"
#define LOADER_PATH APP "/loader.dol"

static void *g_xfb;
/* The SD card is mounted. Only the network copy and the failure note use it. */
static int g_card;
/* --card-log: offer the marked benchmark log for recovery. */
static int g_card_log;
/* A run sent over the network. Its failure is written to the card. */
static int g_net_run;
/* The reset button: back to the Homebrew Channel. */
static int g_reset;

/*
 * Unmount before any way out, so the files' sizes, the FAT and libdvm's
 * cache reach the card.
 */
static void card_off(void)
{
	if (!g_card)
		return;
	fatUnmount("sd");
	fatUnmount("usb");
	g_card = 0;
}

static void say_init(void)
{
	GXRModeObj *mode;

	VIDEO_Init();
	mode = VIDEO_GetPreferredMode(NULL);
	g_xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
	console_init(g_xfb, 20, 20, mode->fbWidth, mode->xfbHeight,
		     mode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(mode);
	VIDEO_SetNextFramebuffer(g_xfb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (mode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();
}

/* ---- The way back to this loader (return_area.h) ---- */

static int stub_is_ours(void)
{
	const uint32_t *s = (const uint32_t *)(uintptr_t)XI_RETURN_STUB;

	return memcmp((const void *)(XI_RETURN_STUB + 4u), "STUBHAXX", 8) ==
		       0 &&
	       xi_return_read(&s[3]) == XI_RETURN_MAGIC;
}

static void on_reset(u32 irq, void *ctx)
{
	(void)irq;
	(void)ctx;
	__atomic_store_n(&g_reset, 1, __ATOMIC_RELAXED);
}

static int reset_pressed(void)
{
	return __atomic_load_n(&g_reset, __ATOMIC_RELAXED);
}

/*
 * NOP the Homebrew Channel stub's writes of HID4 (mtspr 1011), as xiwl's
 * wl_platform_cpu_tune does in the program. The program leaves the L2 in
 * its fast mode, and writing HID4 under it is the unsafe step.
 */
static int hbc_stub_unhid4(uint32_t *w, uint32_t words)
{
	int n = 0;

	for (uint32_t i = 0; i < words; ++i) {
		if ((w[i] & 0xFC1FFFFFu) == 0x7C13FBA6u) {
			w[i] = 0x60000000u;
			++n;
		}
	}
	return n;
}

/* Put the Homebrew Channel's stub back at 0x80001800, when it was kept. */
static void hbc_stub_back(void)
{
	struct XiReturnArea *const a = xi_return_area();

	if (stub_is_ours() && xi_return_read(&a->hbc_saved)) {
		memcpy((void *)XI_RETURN_STUB, (const void *)a->hbc_stub,
		       XI_RETURN_STUB_BYTES);
		hbc_stub_unhid4((uint32_t *)XI_RETURN_STUB,
				XI_RETURN_STUB_BYTES / 4u);
		DCFlushRange((void *)XI_RETURN_STUB, XI_RETURN_STUB_BYTES);
		ICInvalidateRange((void *)XI_RETURN_STUB, XI_RETURN_STUB_BYTES);
	}
}

/*
 * Leave our stub at 0x80001800 only while the area holds a loader it can
 * start. The stub copies whatever is in the area, so an empty area would
 * make it jump into garbage.
 */
static void stub_settle(void)
{
	if (stub_is_ours() && !xi_return_area_valid())
		hbc_stub_back();
}

static void back_to_hbc(void)
{
	struct XiReturnArea *const a = xi_return_area();

	printf("\n  Reset: back to the Homebrew Channel.\n");
	hbc_stub_back();
	/* No loader in the area: the next program takes MEM2 whole again. */
	a->magic = 0;
	DCFlushRange((void *)XI_RETURN_AT, 32);
	card_off();
	exit(0);
}

/*
 * Show a message, then go back after a few seconds: to this loader when its
 * stub is in place, else to the Homebrew Channel. A network run's failure
 * also goes to the card, which the program logs at its next start.
 */
static void fail(const char *what)
{
	printf("\n%s\n\nBack to %s in 5 seconds.\n", what,
	       stub_is_ours() && xi_return_area_valid() ?
		       "this loader" :
		       "the Homebrew Channel");
	if (g_net_run && !g_card)
		g_card = fatInitDefault();
	if (g_net_run && g_card) {
		FILE *f = fopen(FAIL_NOTE, "wb");

		if (f) {
			fprintf(f, "%s\n", what);
			fclose(f);
		}
	}
	card_off();
	stub_settle();
	for (int i = 0; i < 300; ++i) {
		if (reset_pressed())
			back_to_hbc();
		VIDEO_WaitVSync();
	}
	exit(1);
}

static uint32_t g_crc_table[256];

static uint32_t crc32_of(const uint8_t *p, uint32_t n)
{
	uint32_t c;

	if (!g_crc_table[1]) {
		for (uint32_t i = 0; i < 256; ++i) {
			c = i;
			for (int k = 0; k < 8; ++k)
				c = c & 1u ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			g_crc_table[i] = c;
		}
	}
	c = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < n; ++i)
		c = g_crc_table[(c ^ p[i]) & 255u] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

/* Reads the card's copy into buf when it is n bytes with CRC-32 crc. */
static int net_copy_read(uint8_t *buf, uint32_t n, uint32_t crc)
{
	FILE *f = fopen(NET_COPY_CRC, "rb");
	char text[32] = { 0 };
	size_t got;
	long size;
	int ok;

	if (!f)
		return 0;
	got = fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	if (!got || strtoul(text, NULL, 16) != crc)
		return 0;
	f = fopen(NET_COPY, "rb");
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	ok = size == (long)n;
	for (uint32_t at = 0; ok && at < n;) {
		const uint32_t step = n - at < (1u << 20) ? n - at : (1u << 20);

		ok = fread(buf + at, 1, step, f) == step;
		at += step;
	}
	fclose(f);
	return ok && crc32_of(buf, n) == crc;
}

/*
 * Keeps the program for the next run: the bytes first, then the CRC, so an
 * interrupted write leaves no CRC that matches.
 */
static void net_copy_write(const uint8_t *buf, uint32_t n, uint32_t crc)
{
	FILE *f;
	int ok;

	remove(NET_COPY_CRC);
	f = fopen(NET_COPY, "wb");
	if (!f)
		return;
	ok = fwrite(buf, 1, n, f) == n;
	fclose(f);
	if (!ok)
		return;
	f = fopen(NET_COPY_CRC, "wb");
	if (!f)
		return;
	fprintf(f, "%08x\n", (unsigned int)crc);
	fclose(f);
}

/* One line of the exchange, a byte at a time. "" when the PC closed. */
static void recv_line(s32 c, char *line, uint32_t room)
{
	uint32_t used = 0;

	while (used + 1 < room) {
		const s32 r = net_recv(c, line + used, 1, 0);

		if (r <= 0 || line[used] == '\n')
			break;
		++used;
	}
	line[used] = '\0';
}

static int recv_all(s32 c, uint8_t *to, uint32_t n)
{
	for (uint32_t got = 0; got < n;) {
		const uint32_t want = n - got < 65536u ? n - got : 65536u;
		const s32 r = net_recv(c, to + got, (s32)want, 0);

		if (r <= 0)
			return 0;
		got += (uint32_t)r;
	}
	return 1;
}

static char g_args[8192];
static int g_args_n = -1;

static int area_bytes_ok(void)
{
	struct XiReturnArea *const a = xi_return_area();

	return xi_return_area_valid() &&
	       crc32_of((const uint8_t *)XI_RETURN_DOL_AT,
			xi_return_read(&a->dol_size)) ==
		       xi_return_read(&a->copy_crc);
}

/*
 * "LOADER <size> <crc>": this loader's DOL for the return area. "HAVE" when
 * the area holds it already, else "SEND". The bytes land in scratch first
 * and reach the area only once their CRC is right, so the area's loader is
 * never left half replaced.
 */
static int net_loader(s32 c, const char *line, uint8_t *scratch,
		      uint32_t scratch_room)
{
	struct XiReturnArea *const a = xi_return_area();
	char *after = NULL;
	const unsigned long n = strtoul(line + 7, &after, 10);
	const uint32_t crc = (uint32_t)strtoul(after, NULL, 16);

	if (n < sizeof(struct DolHeader) || n > XI_RETURN_DOL_ROOM ||
	    n > scratch_room) {
		net_send(c, "FAIL size\n", 10, 0);
		return 0;
	}
	if (xi_return_read(&a->dol_size) == n &&
	    xi_return_read(&a->dol_crc) == crc && area_bytes_ok()) {
		net_send(c, "HAVE\n", 5, 0);
		return 1;
	}
	net_send(c, "SEND\n", 5, 0);
	if (!recv_all(c, scratch, (uint32_t)n))
		return 0;
	if (crc32_of(scratch, (uint32_t)n) != crc) {
		net_send(c, "FAIL crc\n", 9, 0);
		return 0;
	}
	/* No loader in the area for as long as it is being written. */
	a->magic = 0;
	DCFlushRange((void *)XI_RETURN_AT, 32);
	memcpy((void *)XI_RETURN_DOL_AT, scratch, n);
	a->dol_size = (uint32_t)n;
	a->dol_crc = crc;
	/* return_install fills in the argument block and sets this again. */
	a->copy_crc = crc;
	a->magic = XI_RETURN_MAGIC;
	DCFlushRange((void *)XI_RETURN_AT, XI_RETURN_BYTES);
	printf("\n  This loader kept for the way back (%lu KB)", n >> 10);
	net_send(c, "OK\n", 3, 0);
	return 1;
}

/*
 * What the PC may send after the program, before "GO": "LOADER" (see
 * net_loader) and "ARGS <size>", the program's arguments in place of this
 * loader's own. A loader started by its stub has no arguments but
 * --program=. Returns 1 on "GO", 0 when the PC closed or sent something
 * unknown.
 */
static int net_extras(s32 c, uint8_t *scratch, uint32_t scratch_room)
{
	for (;;) {
		char line[64];

		recv_line(c, line, sizeof(line));
		if (!line[0])
			return 0;
		if (strcmp(line, "GO") == 0) {
			net_send(c, "OK\n", 3, 0);
			return 1;
		}
		if (strncmp(line, "LOADER ", 7) == 0) {
			if (!net_loader(c, line, scratch, scratch_room))
				return 0;
		} else if (strncmp(line, "ARGS ", 5) == 0) {
			const unsigned long n = strtoul(line + 5, NULL, 10);

			if (n >= sizeof(g_args) ||
			    !recv_all(c, (uint8_t *)g_args, (uint32_t)n)) {
				net_send(c, "FAIL args\n", 10, 0);
				return 0;
			}
			g_args[n] = '\0';
			g_args_n = (int)n;
			net_send(c, "OK\n", 3, 0);
		} else {
			net_send(c, "FAIL what\n", 10, 0);
			return 0;
		}
	}
}

/* MEM2 after the program's bytes, for a LOADER's. left is 0 when full. */
static uint8_t *after_program(uint8_t *buf, uint32_t room, uint32_t n,
			      uint32_t *left)
{
	const uint32_t at = (n + 31u) & ~31u;

	*left = at < room ? room - at : 0u;
	return buf + at;
}

static s32 crash_socket(struct sockaddr_in *at)
{
	const struct XiCrashRecord *r = xi_crash_record();
	s32 s;

	if (!stub_is_ours() || !xi_return_area_valid() ||
	    r->magic != XI_CRASH_MAGIC || r->count > 16)
		return -1;
	s = net_socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		printf("\n  Cannot open exception report socket (%d)", (int)s);
	} else if (net_bind(s, (struct sockaddr *)at, sizeof(*at)) < 0) {
		printf("\n  Cannot bind exception report socket");
		net_close(s);
		return -1;
	}
	return s;
}

static void serve_crash(s32 sock)
{
	struct sockaddr_in peer;
	socklen_t len = sizeof(peer);
	/* One byte more than a query, to tell it from a cut longer one. */
	uint8_t request[21];
	const struct XiCrashRecord *r = xi_crash_record();

	if (net_recvfrom(sock, request, sizeof(request), 0,
			 (struct sockaddr *)&peer, &len) == 20 &&
	    memcmp(r, request, 20) == 0)
		net_sendto(sock, r, sizeof(*r), 0, (struct sockaddr *)&peer,
			   len);
}

/* A port of its own leaves older loaders and the upload exchange alone. */
static s32 card_log_socket(struct sockaddr_in at, int port)
{
	const u32 one = 1;
	s32 sock;

	if (!g_card_log || !g_card || port >= 65535)
		return -1;
	sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
	if (sock < 0)
		return -1;
	(void)net_setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	at.sin_port = htons((u16)(port + 1));
	if (net_bind(sock, (struct sockaddr *)&at, sizeof(at)) < 0 ||
	    net_listen(sock, 1) < 0) {
		net_close(sock);
		return -1;
	}
	return sock;
}

/*
 * As with the game's log stream: when IOS takes only a prefix of a send,
 * the whole record is sent again and the receiver drops the prefix.
 */
static int card_log_io(s32 sock, void *memory, uint32_t size, int writing,
		       uint64_t start)
{
	uint8_t *p = memory;
	uint64_t last = gettime();

	while (size && !reset_pressed() &&
	       ticks_to_millisecs(gettime() - start) < 90000 &&
	       ticks_to_millisecs(gettime() - last) < 3000) {
		const u32 events = writing ? POLLOUT : POLLIN;
		struct pollsd poll = { sock, events, 0 };
		const int ready = net_poll(&poll, 1, 100);
		const int count = (int)size;
		int got;

		if (ready < 0 ||
		    (poll.revents & (POLLERR | POLLHUP | POLLNVAL)))
			return 0;
		if (!(poll.revents & events))
			continue;
		got = writing ? net_send(sock, p, count, 0) :
				net_recv(sock, p, count, 0);
		if (got == -EAGAIN || (writing && got > 0 && got < count))
			continue;
		if (got <= 0)
			return 0;
		size -= (uint32_t)got;
		p += got;
		last = gettime();
	}
	return !size;
}

/* Sends the card's log from offset resume, in net_ring.h records. */
static void send_card_log(s32 sock, const uint8_t *buf, long size,
			  unsigned long resume, uint64_t start)
{
	char head[40];
	const int len = snprintf(head, sizeof(head), "LOG3 %ld %08x\n", size,
				 (unsigned int)crc32_of(buf, (uint32_t)size));
	uint8_t record[XI_NET_REC_HEAD + XI_NET_REC_MAX];
	uint32_t at = (uint32_t)resume;

	if (card_log_io(sock, head, (uint32_t)len, 1, start)) {
		while (at < (uint32_t)size) {
			const uint32_t left = (uint32_t)size - at;
			const uint32_t n =
				left < XI_NET_REC_MAX ? left : XI_NET_REC_MAX;
			const uint32_t bytes =
				xi_net_record(record, at, buf + at, n);

			if (!card_log_io(sock, record, bytes, 1, start))
				break;
			at += n;
		}
	}
	if (at == (uint32_t)size) {
		/*
		 * IOS can drop its queued tail at net_close. Wait for the PC
		 * to check it, within the usual time limits.
		 */
		char ack[4];

		card_log_io(sock, ack, sizeof(ack), 0, start);
	}
}

static void serve_card_log(s32 listener, uint8_t *buf, uint32_t room)
{
	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);
	const s32 sock =
		net_accept(listener, (struct sockaddr *)&peer, &peer_len);
	uint64_t start;
	char key[XI_CARD_LOG_KEY_LEN + 1];
	char request[9];
	char fail_msg[] = "NO LOG\n";

	if (sock < 0)
		return;
	start = gettime();
	/* 4 is IOS's non-blocking flag. */
	if (net_fcntl(sock, F_SETFL, 4) >= 0 &&
	    card_log_io(sock, key, sizeof(key), 0, start) &&
	    key[XI_CARD_LOG_KEY_LEN] == '\n' &&
	    card_log_io(sock, request, sizeof(request), 0, start) &&
	    request[8] == '\n') {
		char *end;
		unsigned long resume;
		FILE *f;

		key[XI_CARD_LOG_KEY_LEN] = '\0';
		request[8] = '\0';
		resume = strtoul(request, &end, 16);
		f = xi_card_log_key(key) ? fopen(APP "/host64.log", "rb") :
					   NULL;
		if (f) {
			char first[sizeof(XI_CARD_LOG_BEGIN) +
				   XI_CARD_LOG_KEY_LEN + 1];
			char expected[sizeof(first)];
			long size = -1;
			int ok;

			snprintf(expected, sizeof(expected),
				 XI_CARD_LOG_BEGIN "%s\n", key);
			if (fgets(first, sizeof(first), f) &&
			    !strcmp(first, expected) &&
			    fseek(f, 0, SEEK_END) == 0)
				size = ftell(f);
			ok = end == request + 8 && size > 0 &&
			     resume < (unsigned long)size &&
			     (unsigned long)size <= room &&
			     (unsigned long)size <= XI_CARD_LOG_LIMIT &&
			     fseek(f, 0, SEEK_SET) == 0 &&
			     fread(buf, 1, (size_t)size, f) == (size_t)size;
			fclose(f);
			if (ok) {
				send_card_log(sock, buf, size, resume, start);
				net_close(sock);
				return;
			}
		}
	}
	card_log_io(sock, fail_msg, sizeof(fail_msg) - 1, 1, start);
	net_close(sock);
}

/*
 * Opens the program's port. The run before's loader had it and may still be
 * closing it in IOS's stack, so the port is reused and the bind tried again
 * for a while.
 */
static s32 program_server(struct sockaddr_in *at, int port)
{
	const u32 one = 1;
	const s32 server = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
	s32 bound = -1;

	if (server < 0)
		return -1;
	memset(at, 0, sizeof(*at));
	at->sin_len = sizeof(*at);
	at->sin_family = AF_INET;
	at->sin_port = htons((u16)port);
	at->sin_addr.s_addr = INADDR_ANY;
	(void)net_setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one,
			     sizeof(one));
	for (int tries = 0; tries < 60; ++tries) {
		bound = net_bind(server, (struct sockaddr *)at, sizeof(*at));
		if (bound >= 0)
			break;
		for (int k = 0; k < 60; ++k) {
			if (reset_pressed())
				back_to_hbc();
			VIDEO_WaitVSync();
		}
	}
	if (bound < 0 || net_listen(server, 1) < 0) {
		net_close(server);
		printf("\n  (bind %d)", (int)bound);
		return -2;
	}
	return server;
}

/*
 * Waits for a PC's first line, in half seconds so the reset button is seen.
 * Meanwhile it answers crash report queries and card log requests. Returns
 * the connection.
 */
static s32 program_wait(s32 server, struct sockaddr_in *at, int port,
			uint8_t *buf, uint32_t room, char *line, uint32_t cap)
{
	const s32 report = crash_socket(at);
	const s32 log_server = card_log_socket(*at, port);
	const int log_index = report >= 0 ? 2 : 1;
	s32 c = -1;

	for (;;) {
		struct pollsd p[3] = { { server, POLLIN, 0 },
				       { report, POLLIN, 0 } };
		struct sockaddr_in from;
		socklen_t from_len = sizeof(from);

		p[log_index] = (struct pollsd){ log_server, POLLIN, 0 };
		if (reset_pressed()) {
			if (log_server >= 0)
				net_close(log_server);
			net_close(server);
			back_to_hbc();
		}
		if (net_poll(p, log_index + (log_server >= 0), 500) <= 0)
			continue;
		if (report >= 0 && (p[1].revents & 1u))
			serve_crash(report);
		if (log_server >= 0 && (p[log_index].revents & POLLIN))
			serve_card_log(log_server, buf, room);
		if (!(p[0].revents & 1u))
			continue;
		c = net_accept(server, (struct sockaddr *)&from, &from_len);
		if (c < 0)
			continue;
		recv_line(c, line, cap);
		if (line[0])
			break;
		net_close(c);
		c = -1;
	}
	if (report >= 0)
		net_close(report);
	if (log_server >= 0)
		net_close(log_server);
	net_close(server);
	return c;
}

/* Takes the program's bytes into buf. NULL, or a message for fail(). */
static const char *program_recv(s32 c, uint8_t *buf, unsigned long n,
				uint32_t crc)
{
	uint32_t dots = 0;

	net_send(c, "SEND\n", 5, 0);
	printf("\n  Receiving %lu KB", n >> 10);
	for (uint32_t got = 0; got < n;) {
		const uint32_t want = n - got < 65536u ? n - got : 65536u;
		const s32 r = net_recv(c, buf + got, (s32)want, 0);

		if (r <= 0)
			return "The program's bytes stopped coming.";
		got += (uint32_t)r;
		for (; dots < got >> 20; ++dots)
			printf(".");
	}
	if (crc && crc32_of(buf, (uint32_t)n) != crc) {
		net_send(c, "FAIL crc\n", 9, 0);
		return "The program's bytes came wrong (CRC).";
	}
	net_send(c, "OK\n", 3, 0);
	return NULL;
}

/*
 * The program from the network: listens on port, takes "PROGRAM <size>
 * <crc>\n", then the card's copy or the bytes into buf (at most room), then
 * net_extras. Returns NULL and the size, or a message for fail().
 */
static const char *net_program(int port, uint8_t *buf, uint32_t room,
			       uint32_t *size)
{
	const u32 ip = net_gethostip();
	struct sockaddr_in at;
	char line[64];
	unsigned long n = 0;
	char *after = NULL;
	uint32_t crc, left = 0;
	uint8_t *scratch;
	const char *why;
	s32 server, c;
	int go;

	printf("  The Wii is at %u.%u.%u.%u: waiting for the program on port %d (Reset: the Homebrew Channel)",
	       (unsigned int)(ip >> 24), (unsigned int)(ip >> 16) & 255u,
	       (unsigned int)(ip >> 8) & 255u, (unsigned int)ip & 255u, port);
	server = program_server(&at, port);
	if (server == -1)
		return "The network has no socket for the program.";
	if (server < 0)
		return "The program's port could not be opened.";
	c = program_wait(server, &at, port, buf, room, line, sizeof(line));
	if (strncmp(line, "PROGRAM ", 8) == 0)
		n = strtoul(line + 8, &after, 10);
	if (!after || n < sizeof(struct DolHeader) || n > room) {
		net_send(c, "FAIL size\n", 10, 0);
		net_close(c);
		return "The program sent over the network is not one this loader can take.";
	}
	crc = (uint32_t)strtoul(after, NULL, 16);
	scratch = after_program(buf, room, (uint32_t)n, &left);
	if (crc && g_card && net_copy_read(buf, (uint32_t)n, crc)) {
		printf("\n  The card has this program (%lu KB)", n >> 10);
		net_send(c, "HAVE\n", 5, 0);
		go = net_extras(c, scratch, left);
		net_close(c);
		if (!go)
			return "The PC ended the exchange before GO (see its log).";
		*size = (uint32_t)n;
		return NULL;
	}
	why = program_recv(c, buf, n, crc);
	if (why) {
		net_close(c);
		return why;
	}
	go = net_extras(c, scratch, left);
	net_close(c);
	if (!go)
		return "The PC ended the exchange before GO (see its log).";
	*size = (uint32_t)n;
	if (crc && g_card) {
		printf("\n  Keeping it on the card for the next run");
		net_copy_write(buf, (uint32_t)n, crc);
	}
	return NULL;
}

static int in(uint32_t a, uint32_t n, uint32_t lo, uint32_t hi)
{
	return a >= lo && n <= hi - lo && a - lo <= hi - lo - n;
}

static int overlap(uint32_t a, uint32_t n, uint32_t b, uint32_t m)
{
	return a < b + m && b < a + n;
}

/*
 * Puts a command line (used bytes at line_at) into a DOL's argument block,
 * when it has one. libogc's crt0 has the marker '_arg' after the entry's
 * first word and its struct __argv after that (magic, command line,
 * length), which the Homebrew Channel fills. copy is the DOL's bytes.
 * Returns 0 when there is no block.
 */
static int put_args(const struct DolHeader *h, uint8_t *copy, uint32_t line_at,
		    uint32_t used)
{
	for (int i = 0; i < 18; ++i) {
		const uint32_t at = h->entry + 4u;
		uint32_t *block;

		if (!h->size[i] || at < h->addr[i] ||
		    at + 16u > h->addr[i] + h->size[i])
			continue;
		block = (uint32_t *)(copy + h->off[i] + (at - h->addr[i]));
		if (block[0] != 0x5F617267u)
			return 0;
		block[1] = 0x5F617267u; /* ARGV_MAGIC */
		block[2] = line_at;
		block[3] = used;
		DCFlushRange(block, 16);
		return 1;
	}
	return 0;
}

/*
 * Puts this loader's stub at 0x80001800, keeping the Homebrew Channel's
 * first, and gives the area's copy of this loader its command line,
 * "--program=net:<port>". Does nothing when the area holds no loader, as
 * when the PC sent none.
 */
static void return_install(int port)
{
	struct XiReturnArea *const a = xi_return_area();
	const uint32_t ret_n = (uint32_t)(xi_ret_end - xi_ret);
	const uint32_t go_n = (uint32_t)(xi_go_end - xi_go);
	char *const line = (char *)XI_RETURN_LINE_AT;
	uint8_t *const dol = (uint8_t *)XI_RETURN_DOL_AT;
	int used;

	if (!xi_return_area_valid()) {
		/* A stub from a run before would copy an empty area. */
		stub_settle();
		printf("\n  (no loader kept: an exit goes back to the Homebrew Channel)");
		return;
	}
	if (ret_n + go_n > XI_RETURN_STUB_BYTES)
		return;
	if (!stub_is_ours()) {
		const int hbc = memcmp((const void *)(XI_RETURN_STUB + 4u),
				       "STUBHAXX", 8) == 0;

		if (hbc)
			memcpy((void *)a->hbc_stub,
			       (const void *)XI_RETURN_STUB,
			       XI_RETURN_STUB_BYTES);
		a->hbc_saved = (uint32_t)hbc;
		a->runs = 0;
	}
	a->port = (uint32_t)port;
	/* A new program must never inherit the last one's crash report. */
	xi_crash_record()->magic = 0;
	++a->runs;
	used = snprintf(line, XI_RETURN_LINE_BYTES, "%s%c--program=net:%d",
			LOADER_PATH, 0, port) +
	       1;
	if (g_card_log &&
	    (size_t)used + sizeof("--card-log") <= XI_RETURN_LINE_BYTES) {
		memcpy(line + used, "--card-log", sizeof("--card-log"));
		used += sizeof("--card-log");
	}
	DCFlushRange(line, XI_RETURN_LINE_BYTES);
	put_args((const struct DolHeader *)dol, dol, XI_RETURN_LINE_AT,
		 (uint32_t)used);
	a->copy_crc = crc32_of(dol, a->dol_size);
	DCFlushRange((void *)XI_RETURN_AT, XI_RETURN_BYTES);
	memcpy((void *)XI_RETURN_STUB, xi_ret, ret_n);
	memcpy((void *)(XI_RETURN_STUB + ret_n), xi_go, go_n);
	DCFlushRange((void *)XI_RETURN_STUB, ret_n + go_n);
	ICInvalidateRange((void *)XI_RETURN_STUB, ret_n + go_n);
	printf("\n  An exit or a crash comes back to this loader (run %u; reset while it waits: the Homebrew Channel)",
	       (unsigned int)a->runs);
}

/*
 * Brings up the network: net_init until it stops answering -EAGAIN, tried
 * again after a failure, with IOS reloaded every tenth try. It runs on its
 * own thread because net_init can block in IOS, and the main thread must
 * keep watching the reset button and the clock.
 */
#define NET_LIMIT_S 90
/* 0 starting, 1 up, -1 told to stop. */
static int g_net_state;

static int net_state(void)
{
	return __atomic_load_n(&g_net_state, __ATOMIC_ACQUIRE);
}

static void *net_thread(void *arg)
{
	(void)arg;
	for (int tries = 1; net_state() == 0; ++tries) {
		s32 r;

		while ((r = net_init()) == -EAGAIN && net_state() == 0)
			usleep(16000);
		if (r >= 0 && net_state() == 0) {
			__atomic_store_n(&g_net_state, 1, __ATOMIC_RELEASE);
			break;
		}
		if (net_state() != 0)
			break;
		printf(" (%d)", (int)r);
		net_deinit();
		if (tries % 10 == 0 && net_state() == 0) {
			printf(" [IOS reloaded]");
			IOS_ReloadIOS(IOS_GetVersion());
		}
		usleep(1000000);
	}
	return NULL;
}

/* Reloading IOS ends the network request still in flight. */
static void net_give_up(const char *why)
{
	__atomic_store_n(&g_net_state, -1, __ATOMIC_RELEASE);
	printf("\n  %s: IOS reloaded, back to the Homebrew Channel.\n", why);
	IOS_ReloadIOS(IOS_GetVersion());
	back_to_hbc();
}

static void net_up_forever(void)
{
	static u8 stack[16 * 1024] __attribute__((aligned(32)));
	lwp_t t;
	u64 start;
	u32 dots = 0;

	printf("  Starting the network (up to %d s; Reset: the Homebrew Channel)",
	       NET_LIMIT_S);
	__atomic_store_n(&g_net_state, 0, __ATOMIC_RELEASE);
	if (LWP_CreateThread(&t, net_thread, NULL, stack, sizeof(stack), 60) !=
	    0) {
		/* No thread: try on this one, with no time limit. */
		net_thread(NULL);
		printf("\n");
		return;
	}
	start = gettime();
	while (net_state() != 1) {
		const u32 ms = (u32)ticks_to_millisecs(gettime() - start);

		if (reset_pressed())
			net_give_up("Reset");
		if (ms >= NET_LIMIT_S * 1000u)
			net_give_up("No network in 90 s");
		if (ms / 10000u > dots) {
			dots = ms / 10000u;
			printf(".");
		}
		VIDEO_WaitVSync();
	}
	LWP_JoinThread(t, NULL);
	printf("\n");
}

/*
 * Every section must sit where memory is, clear of the copy in MEM2, the
 * low memory with the reload stub, go.S and the return area.
 */
static void check_sections(const struct DolHeader *h, uint32_t copy_at,
			   uint32_t size)
{
	for (int i = 0; i < 19; ++i) {
		const uint32_t a = i < 18 ? h->addr[i] : h->bss_addr;
		const uint32_t n = i < 18 ? h->size[i] : h->bss_size;

		if (!n)
			continue;
		if (i < 18 && (h->off[i] > size || n > size - h->off[i]))
			fail("The program is cut short.");
		if (!(in(a, n, 0x80003400u, ARGS_AT) ||
		      in(a, n, 0x90000000u, 0x93400000u)) ||
		    overlap(a, n, copy_at, size) ||
		    overlap(a, n, GO_AT, GO_ROOM) ||
		    overlap(a, n, XI_RETURN_AT, XI_RETURN_BYTES))
			fail("The program has a section where this loader cannot put it.");
	}
}

/*
 * The command line: the program's path, then its arguments, each ended by
 * a 0. They are the ones the PC sent, else this loader's own except
 * --program=. They go into the program's argument block when it has one.
 */
static void program_args(const struct DolHeader *h, uint8_t *buf, int first,
			 int argc, char **argv)
{
	char *const line = (char *)ARGS_AT;
	const uint32_t path_n = (uint32_t)strlen(PROGRAM_PATH) + 1u;
	uint32_t used = path_n, count = 1;

	memcpy(line, PROGRAM_PATH, path_n);
	if (g_args_n >= 0) {
		for (int at = 0; at < g_args_n;) {
			const uint32_t n = (uint32_t)strlen(g_args + at) + 1u;

			if (used + n > ARGS_ROOM / 2)
				break;
			memcpy(line + used, g_args + at, n);
			used += n;
			at += (int)n;
			++count;
		}
	} else {
		for (int i = first; i < argc; ++i) {
			const char *a = argv[i];
			uint32_t n;

			if (!a || strncmp(a, "--program=", 10) == 0)
				continue;
			n = (uint32_t)strlen(a) + 1u;
			if (used + n > ARGS_ROOM / 2)
				break;
			memcpy(line + used, a, n);
			used += n;
			++count;
		}
	}
	DCFlushRange(line, used);
	if (put_args(h, buf, ARGS_AT, used))
		printf(" %u argument(s)", (unsigned int)count);
}

int main(int argc, char **argv)
{
	const char *named = NULL;
	int net_port = (int)XI_RETURN_PORT;
	int first;
	uint8_t *buf;
	uint32_t room, got = 0, go_n;
	const char *why;
	const struct DolHeader *h;

	say_init();
	printf("\n\n  XI on Anything's loader\n");
	SYS_SetResetCallback(on_reset);

	/*
	 * wiiload passes the first argument sent as argv[0], so an argv[0]
	 * that starts with "--" is an option.
	 */
	first = argc > 0 && argv && argv[0] && strncmp(argv[0], "--", 2) == 0 ?
			0 :
			1;
	for (int i = first; i < argc; ++i) {
		if (argv[i] && strncmp(argv[i], "--program=", 10) == 0)
			named = argv[i] + 10;
		else if (argv[i] && strcmp(argv[i], "--card-log") == 0)
			g_card_log = 1;
	}
	if (named && strncmp(named, "net:", 4) == 0)
		net_port = atoi(named + 4);
	g_net_run = 1;
	if (net_port <= 0 || net_port > 65535)
		fail("--program=net:<port> wants a port.");
	/* Keep MEM2's arena below the return area before anything takes it. */
	if ((uintptr_t)SYS_GetArena2Hi() > XI_RETURN_AT)
		SYS_SetArena2Hi((void *)(uintptr_t)XI_RETURN_AT);
	/*
	 * Started by our own stub: IOS is as the program left it, with its
	 * handles open, the network's among them. Reload it first.
	 */
	if (stub_is_ours()) {
		printf("  Back from a run: reloading IOS %d\n",
		       (int)IOS_GetVersion());
		IOS_ReloadIOS(IOS_GetVersion());
	}
	/* Before the buffer: net_init takes its heap from MEM2's arena. */
	net_up_forever();
	g_card = fatInitDefault();
	if (!g_card)
		printf("  (no SD card: the program comes over the network and is not kept)\n");
	buf = (uint8_t *)(((uintptr_t)SYS_GetArena2Lo() + 31u) &
			  ~(uintptr_t)31u);
	room = (uint32_t)((uintptr_t)SYS_GetArena2Hi() - (uintptr_t)buf);
	why = net_program(net_port, buf, room, &got);
	if (why)
		fail(why);
	net_deinit();

	h = (const struct DolHeader *)buf;
	check_sections(h, (uint32_t)(uintptr_t)buf, got);
	program_args(h, buf, first, argc, argv);
	go_n = (uint32_t)(xi_go_end - xi_go);
	if (go_n > GO_ROOM)
		fail("The loader's own code does not fit.");
	return_install(net_port);

	printf("\n");
	VIDEO_SetBlack(true);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	VIDEO_WaitVSync();
	memcpy((void *)GO_AT, xi_go, go_n);
	DCFlushRange((void *)GO_AT, go_n);
	ICInvalidateRange((void *)GO_AT, go_n);
	DCFlushRange(buf, got);
	/* The card's copy written above needs its size and FAT on the card. */
	card_off();
	SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
	(void)IRQ_Disable();
	((void (*)(const struct DolHeader *, const uint8_t *))GO_AT)(h, buf);
	return 0;
}
