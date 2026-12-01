/* The addon host's interface to host64 (host/addons/). See docs/addons.md. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AddonsSetup {
	const char *
		data_dir; /* where ashita/, windower/ and xi/ live (created if missing) */
	const char *game_dir; /* the game's install folder on the host */
	const char *const *
		dat_overlays; /* DAT overlay folders, first wins (resources read through them) */
	unsigned ndat_overlays;
	/*
	 * host64's frame rate. fps_field returns where the game keeps its
	 * divisor, 0 if not known. fps_request takes the divisor an addon
	 * asks for this session, or -1 for the player's own. Ashita's fps
	 * addon asks by writing that field, Windower by "//config"
	 * FrameRateDivisor. Both are NULL when there is no frame rate to
	 * change (the harness).
	 */
	uint32_t (*fps_field)(void);
	void (*fps_request)(int divisor);
} AddonsSetup;

/*
 * Call before the game starts. Installs the wraps (command line, chat log,
 * packets) and the input and overlay hooks. Nothing runs until the first
 * frame.
 */
void addons_init(const AddonsSetup *s);
/* Every frame, from the D3D8 Present hook (game thread, guest lock held). */
void addons_frame(void);
/*
 * Call when the game is ending (/shutdown, the window closing). Runs every
 * addon's unload, once.
 */
void addons_shutdown(void);
/*
 * The installed addons for Config > Addons (modern.c), where the player
 * switches them on and off.
 */
const struct ModernAddons *addons_menu(void);
/*
 * --addon-harness. Runs a script of addon loads, commands, packets and
 * frames with the game's image mapped but the game not started: no window,
 * no GPU. Chat lines go to stdout. Returns the exit code.
 */
int addons_harness(const char *script);

/*
 * Packet access for host code outside the addon host (host/cexi.c,
 * host64.c). Works only while the addon host is on.
 *
 * A tap sees each packet the game receives, header included, before the
 * game and the addons do. Up to four taps run in the order set. Setting a
 * tap installs the packet hooks.
 *
 * send queues a packet for the server with the next buffer the game sends.
 */
void addons_packet_tap(void (*tap)(const uint8_t *p, size_t n));
void addons_packet_send(const uint8_t *p, size_t n);

#ifdef __cplusplus
}
#endif
