#include "zone_time.h"
#include "runtime.h"

enum { IDLE, MIXED_FRAME, WAIT_LOADING, WAIT_TERRAIN };
int xi_zone_time_on, xi_zone_time_pending;
static uint32_t visit, last_picks, last_lists;
static int zone;
static uint64_t start_ms;

void xi_zone_time_packet(uint16_t id, const uint8_t *packet, size_t len,
			 uint64_t receipt_ms)
{
	if (xi_zone_time_pending)
		rt_log("[zone-time] visit=%u zone=%d cancelled=%s\n", visit,
		       zone, id == 0x00a ? "new-zone-in" : "zone-out");
	xi_zone_time_pending = IDLE;
	if (id == 0x00a) {
		++visit;
		zone = len >= 0x32 ? packet[0x30] | packet[0x31] << 8 : -1;
		start_ms = receipt_ms;
		xi_zone_time_pending = MIXED_FRAME;
		rt_log("[zone-time] visit=%u zone=%d receipt_ms=%llu\n", visit,
		       zone, (unsigned long long)start_ms);
	}
}

/*
 * Just after wl_d3d8_present returns. Discard the frame straddling receipt,
 * even if it drew terrain: the draw can predate the packet. A separate low-draw
 * frame without a map pick must precede the list.
 */
void xi_zone_time_present(uint32_t frame, uint32_t frame_draws)
{
	const uint64_t ms = rt_monotonic_ns() / 1000000ull - start_ms;
	uint32_t picks, lists;

	gxworld_zone_counts(&picks, &lists);
	if (ms >= 300000) {
		rt_log("[zone-time] visit=%u zone=%d timeout frame=%u\n", visit,
		       zone, frame);
		xi_zone_time_pending = IDLE;
	} else if (xi_zone_time_pending == MIXED_FRAME)
		xi_zone_time_pending = WAIT_LOADING;
	else if (xi_zone_time_pending == WAIT_LOADING && picks == last_picks &&
		 lists == last_lists && frame_draws <= 20)
		xi_zone_time_pending = WAIT_TERRAIN;
	else if (xi_zone_time_pending == WAIT_TERRAIN && lists != last_lists) {
		rt_log("[zone-time] visit=%u zone=%d frame=%u first_zonegx_ms=%llu\n",
		       visit, zone, frame, (unsigned long long)ms);
		xi_zone_time_pending = IDLE;
	}
	last_picks = picks;
	last_lists = lists;
}
