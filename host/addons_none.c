/*
 * The addon host's interface (host/addons/addons.h) for builds without it:
 * the browser build (tools/build_web.py), where LuaJIT cannot run. Nothing
 * loads and Config > Addons has no page. The packet taps see nothing, so
 * the Mog House and CatsEyeXI detection that use them stay off. The browser
 * gets its own addons (HTML and JS over the canvas).
 */
#include "addons/addons.h"

#ifdef FFXI_WII
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "gwin.h"
#include "host_wii.h"
#include "input.h"
#include "runtime.h"
#include "zone_time.h"

/*
 * The Wii has no addon host, but the host's packet taps (the Mog House,
 * CatsEyeXI) and xi_packet_last still need the packets the game receives:
 * the game's packet decryption is wrapped here as hooks.c does. For runs
 * with nobody at the controls, FFXI_AUTO_LOBBY=1 presses Enter every 2 s
 * until the first zone-in. FFXI_PACKET_LOG=1 logs each packet received and
 * FFXI_FRAME_LOG=<n> every n-th frame.
 */
#define NTAPS 4
static void (*g_taps[NTAPS])(const uint8_t *p, size_t n);
static unsigned int g_ntaps;
static int g_zoned; /* a zone-in (0x00A) seen */

struct last_packet {
	uint16_t size;
	uint64_t when;
	uint8_t data[512];
};
static struct last_packet g_last[0x200]; /* incoming, by id */

#if defined(FFXI_WRAP_PACKET_DECRYPT)
#include "packet_wrap.h"

/* One plain packet: an id in bits 0-8 of its first word. */
static void packet_seen(const uint8_t *p, size_t len, uint64_t now, int log)
{
	uint16_t id = (uint16_t)((p[0] | p[1] << 8) & 0x1FF);
	struct last_packet *l = &g_last[id];

	if (xi_zone_time_on && (id == 0x00a || id == 0x00b))
		xi_zone_time_packet(id, p, len, now);
	if (log)
		rt_log("[packets] in 0x%03X %u bytes\n", id, (unsigned int)len);
	if (id == 0x00A && !__atomic_load_n(&g_zoned, __ATOMIC_RELAXED)) {
		__atomic_store_n(&g_zoned, 1, __ATOMIC_RELAXED);
		rt_log("[recomp] zone-in: zone %u\n",
		       len > 0x32 ? (unsigned int)(p[0x30] | p[0x31] << 8) :
				    0u);
	}
	l->size = (uint16_t)(len < sizeof(l->data) ? len : sizeof(l->data));
	l->when = now;
	memcpy(l->data, p, l->size);
	for (unsigned int i = 0; i < g_ntaps; ++i)
		g_taps[i](p, len);
}

/*
 * cdecl (out, capacity, key, table, in, size). The plain buffer is a 0x1C
 * byte header, then packets whose second byte holds the size in 4-byte
 * units in bits 1-7.
 */
static void wrap_packet_decrypt(Guest *g)
{
	static int log = -1;
	uint32_t out = rt_arg(g, 0), capacity = rt_arg(g, 1);
	const uint8_t *buf;
	uint64_t now;
	int32_t n;

	if (log < 0) {
		const char *e = getenv("FFXI_PACKET_LOG");

		log = e && *e && *e != '0';
	}
	rt_orig_packet_decrypt(g);
	n = (int32_t)g->eax;
	if (n <= 0x1C || (uint32_t)n > capacity || !gwin_is_committed(out) ||
	    !gwin_is_committed(out + (uint32_t)n - 1))
		return;
	buf = GUEST_PTR(out);
	now = rt_monotonic_ns() / 1000000ull;
	for (size_t off = 0x1C; off + 4 <= (size_t)n;) {
		size_t len = (size_t)((buf[off + 1] >> 1) & 0x7F) * 4;

		if (len < 4 || off + len > (size_t)n)
			break;
		packet_seen(buf + off, len, now, log);
		off += len;
	}
}
#endif

void addons_init(const AddonsSetup *s)
{
	(void)s;
#if defined(FFXI_WRAP_PACKET_DECRYPT)
	const char *e = getenv("FFXI_WII_ZONE_TIME");

	xi_zone_time_on = e && !strcmp(e, "1");
	rt_wrap_packet_decrypt = wrap_packet_decrypt;
#endif
}

/* Frames presented, for the Wii's watchdog (platforms/wii/main_wii.c). */
unsigned long xi_addons_frames;

static void frame_log(void)
{
	static long every = -1, frames;
	static uint64_t since;

	if (every < 0)
		every = getenv("FFXI_FRAME_LOG") ?
				atol(getenv("FFXI_FRAME_LOG")) :
				0;
	if (every > 0 && ++frames % every == 0) {
		uint64_t now = rt_monotonic_ns() / 1000000ull;

		rt_log("[frames] %ld (%llu ms for the last %ld)\n", frames,
		       (unsigned long long)(since ? now - since : 0), every);
		since = now;
	}
}

/* Enter, every 2 s from 5 s in, until the first zone-in. */
static void auto_lobby(void)
{
	static int on = -1, held;
	static uint64_t next;
	uint64_t now;

	if (on < 0) {
		const char *e = getenv("FFXI_AUTO_LOBBY");

		on = e && *e && *e != '0';
	}
	if (!on)
		return;
	if (held) {
		input_inject_key(0x1C, 0);
		held = 0;
		return;
	}
	now = rt_monotonic_ns() / 1000000ull;
	if (__atomic_load_n(&g_zoned, __ATOMIC_RELAXED)) {
		rt_log("[recomp] auto lobby: in a zone, done\n");
		on = 0;
		return;
	}
	if (!next)
		next = now + 5000;
	if (now >= next) {
		input_inject_key(0x1C, 1);
		held = 1;
		next = now + 2000;
	}
}

void addons_frame(void)
{
	__atomic_add_fetch(&xi_addons_frames, 1, __ATOMIC_RELAXED);
	frame_log();
	auto_lobby();
}
#else
void addons_init(const AddonsSetup *s)
{
	(void)s;
}
void addons_frame(void)
{
}
#endif
void addons_shutdown(void)
{
}
const struct ModernAddons *addons_menu(void)
{
	return 0;
}
int addons_harness(const char *script)
{
	(void)script;
	return 1;
}
#ifdef FFXI_WII
void addons_packet_tap(void (*tap)(const uint8_t *p, size_t n))
{
	if (tap && g_ntaps < NTAPS)
		g_taps[g_ntaps++] = tap;
}
#else
void addons_packet_tap(void (*tap)(const uint8_t *p, size_t n))
{
	(void)tap;
}
#endif
void addons_packet_send(const uint8_t *p, size_t n)
{
	(void)p, (void)n;
}
size_t xi_packet_last(int outgoing, uint16_t id, uint8_t *out, size_t cap,
		      uint64_t *when_ms)
{
#ifdef FFXI_WII
	size_t n;

	if (outgoing || id >= 0x200 || !g_last[id].size)
		return 0;
	n = g_last[id].size < cap ? g_last[id].size : cap;
	memcpy(out, g_last[id].data, n);
	if (when_ms)
		*when_ms = g_last[id].when;
	return n;
}
#else
	(void)outgoing, (void)id, (void)out, (void)cap, (void)when_ms;
	return 0;
}
#endif

/*
 * Stubs for the addon host's game-struct reader (game.c), its DAT reader
 * (res.c) and Discord's presence, which uses both. The sun shadows then
 * follow the camera, not the character.
 */
#include <stdint.h>
int32_t xi_game_player_index(void)
{
	return -1;
}
uint32_t xi_game_entity(uint32_t index)
{
	(void)index;
	return 0;
}
int xi_game_rd(uint32_t a, void *out, uint32_t n)
{
	(void)a, (void)out, (void)n;
	return 0;
}
/*
 * frame.c reads this as "in game", so the world keeps its speed at 60 fps.
 * Out of the world the menus then run at the player's pace, not 30 fps.
 */
int xi_game_login_status(void)
{
	return 2;
}
void xi_res_setup(const char *game_dir, const char *const *overlays, unsigned n)
{
	(void)game_dir, (void)overlays, (void)n;
}
void discord_init(const char *server)
{
	(void)server;
}
void discord_frame(void)
{
}
void discord_signin_frame(void)
{
}

/*
 * Whether the player is typing in the chat line (the Switch then shows its
 * keyboard: host64.c), without the addon host's hooks.c. Finds the chat
 * manager as hooks.c does, by a pointer in the code that loads it. Its
 * state field is 4 or 5 while the line is open.
 */
#include <string.h>

#include "gwin.h"
#include "runtime.h"

static int committed(uint32_t a, uint32_t n)
{
	if (a < 0x10000u || (uint64_t)a + n > 0xFFF00000ull)
		return 0;
	for (uint32_t p = a & ~0xFFFu; p <= ((a + n - 1) & ~0xFFFu);
	     p += 0x1000)
		if (!gwin_is_committed(p))
			return 0;
	return 1;
}

static uint32_t chat_manager(void)
{
	static uint32_t global;
	if (!global &&
	    rt_image_lo) /* looked for once the game's code is there */
	{
		/* 8B0D???????? 6A?? 5353 8B11 536A?? 6A?? 536A: mov ecx, [global] ... */
		static const uint8_t want[] = { 0x8B, 0x0D, 0,	  0,	0,
						0,    0x6A, 0,	  0x53, 0x53,
						0x8B, 0x11, 0x53, 0x6A, 0,
						0x6A, 0,    0x53, 0x6A };
		static const uint8_t any[] = { 0, 0, 1, 1, 1, 1, 0, 1, 0, 0,
					       0, 0, 0, 0, 1, 0, 1, 0, 0 };
		uint32_t text = rt_image_lo + rt_image_text_rva,
			 size = rt_image_text_size;
		global = 0xFFFFFFFFu;
		if (committed(text, size)) {
			const uint8_t *m = GUEST_PTR(text);
			for (uint32_t i = 0; i + sizeof want <= size; ++i) {
				uint32_t k = 0;
				while (k < sizeof want &&
				       (any[k] || m[i + k] == want[k]))
					++k;
				if (k == sizeof want) {
					global = rd32(text + i + 2);
					break;
				}
			}
		}
	}
	if (!global || global == 0xFFFFFFFFu || !committed(global, 4))
		return 0;
	uint32_t m = rd32(global);
	return m && committed(m, 0xF110) ? m : 0;
}

int xi_chat_typing(void)
{
	uint32_t m = chat_manager();
	uint32_t state = m ? rd32(m + 0xF108) : 0;
	return state == 4 || state == 5;
}
