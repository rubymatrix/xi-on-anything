/*
 * Replay zone timing. Packet decryption and guest Present both hold the guest
 * lock.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

extern int xi_zone_time_on, xi_zone_time_pending;
void xi_zone_time_packet(uint16_t id, const uint8_t *packet, size_t len,
			 uint64_t receipt_ms);
void xi_zone_time_present(uint32_t frame, uint32_t frame_draws);
/*
 * gxworld.c: monotonic low words, including counts already reported by the
 * windowed logs.
 */
void gxworld_zone_counts(uint32_t *picks, uint32_t *lists);
