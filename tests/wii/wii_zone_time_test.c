/*
 * The zone-in timer (platforms/wii/zone_time.c) through the real packet-decrypt
 * tap (host/addons_none.c), with a clock and render counters supplied here.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include "addons/addons.h"
#include "runtime.h"
#include "zone_time.h"

static uint8_t mem[512];
unsigned char *rt_guest_base = mem;
GuestFn rt_wrap_packet_decrypt;
static void decrypted(Guest *g)
{
	(void)g;
} /* plain buffer and returned length already in place */
const GuestFn rt_orig_packet_decrypt = decrypted;
int gwin_is_committed(uint32_t a)
{
	return a < sizeof(mem);
}

static uint64_t clock_ms;
static uint32_t picks, lists, frame;
static char logbuf[2048];
uint64_t rt_monotonic_ns(void)
{
	return clock_ms * 1000000ull;
}
void gxworld_zone_counts(uint32_t *p, uint32_t *l)
{
	*p = picks;
	*l = lists;
}
void rt_log(const char *fmt, ...)
{
	if (strncmp(fmt, "[zone-time] ", 12))
		return;
	size_t n = strlen(logbuf);
	va_list ap;

	va_start(ap, fmt);
	int len = vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);

	va_end(ap);
	assert(len > 0 && (size_t)len < sizeof(logbuf) - n);
}

static void receive(uint8_t id, int copies)
{
	enum { BUF = 64, HEADER = 0x1c, LEN = 0x34 };
	Guest g = { 0 };

	wr32(4, BUF);
	wr32(8, sizeof(mem) - BUF);
	for (int i = 0; i < copies; ++i) {
		uint32_t p = BUF + HEADER + i * LEN;

		wr16(p, id | (LEN / 4 << 9));
		wr16(p + 0x30, 0x123);
	}
	g.eax = HEADER + copies * LEN;
	rt_wrap_packet_decrypt(&g);
}

static void present(uint32_t draws, uint32_t map_picks, uint32_t map_lists)
{
	picks += map_picks;
	lists += map_lists;
	++clock_ms;
	if (xi_zone_time_pending)
		xi_zone_time_present(frame, draws);
	++frame;
}

int main(void)
{
	unsetenv("FFXI_WII_ZONE_TIME");
	addons_init(NULL);
	receive(0xa, 1);
	assert(!xi_zone_time_pending && !*logbuf);
	setenv("FFXI_WII_ZONE_TIME", "10", 1);
	addons_init(NULL);
	receive(0xa, 1);
	assert(!xi_zone_time_pending && !*logbuf);
	setenv("FFXI_WII_ZONE_TIME", "1", 1);
	addons_init(NULL);

	clock_ms = 15000;
	lists = UINT32_MAX -
		1; /* already drawn before receipt, and about to wrap */
	/* same zone AND timestamp, in a single decrypted datagram */
	receive(0xa, 2);
	present(10, 0, 0); /* mixed frame: cannot establish a loading gap */
	present(600, 40, 1); /* old world still drawn */
	present(21, 0, 0); /* no map pick alone isn't a loading screen */
	present(15, 1, 0); /* few draws alone aren't a loading screen, either */
	present(500, 50, 3);
	present(20, 0, 0); /* separate loading frame */
	present(100, 0, 0); /* portrait/menu draws */
	present(500, 30, 0); /* fallback before the first native list */
	clock_ms = 18120;
	present(500, 30, 1);
	present(500, 30, 1);
	assert(!xi_zone_time_pending);

	receive(0xa, 1);
	present(500, 30, 1); /* mixed frame has terrain */
	present(7, 0, 0);
	receive(0xb,
		1); /* out before world; no reuse of the previous loading gap */
	receive(0xa, 1);
	present(500, 30, 1);
	present(500, 30, 1);
	present(7, 0, 0);
	/* never left loading; a much later draw can't complete it */
	clock_ms += 300000;
	present(7, 0, 0);
	present(500, 30, 1);
	assert(!xi_zone_time_pending);

	clock_ms = UINT64_C(1) << 32;
	/* re-entry to the same zone can complete again, with its own clock */
	receive(0xa, 1);
	present(500, 30, 1);
	present(7, 0, 0);
	present(500, 30, 1);
	assert(!xi_zone_time_pending);
	assert(!strcmp(
		logbuf,
		"[zone-time] visit=1 zone=291 receipt_ms=15000\n[zone-time] visit=1 zone=291 cancelled=new-zone-in\n[zone-time] visit=2 zone=291 receipt_ms=15000\n[zone-time] visit=2 zone=291 frame=8 first_zonegx_ms=3121\n[zone-time] visit=3 zone=291 receipt_ms=18122\n[zone-time] visit=3 zone=291 cancelled=zone-out\n[zone-time] visit=4 zone=291 receipt_ms=18124\n[zone-time] visit=4 zone=291 timeout frame=15\n[zone-time] visit=5 zone=291 receipt_ms=4294967296\n[zone-time] visit=5 zone=291 frame=19 first_zonegx_ms=3\n"));
	puts("zone-time: receipt, loading gap, list, cancellation and timeout passed");
	return 0;
}
