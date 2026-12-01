// SPDX-License-Identifier: MIT
// The log file's ring (wii/log_wii.c): the lines on their way to the card, put in by whichever
// thread logs and taken out by the log's writer thread, which alone writes the file. Bytes, not
// slots: a line goes in whole (its text and a '\n') or not at all; a line that does not fit is
// dropped and counted, never waited for (a logging thread must not wait on the card), or, with
// wl_log_ring_put_newest, the oldest whole lines give way to it (counted as dropped the same way),
// so that the newest lines, a run's last ones, are always there. take hands out whole lines, so
// the oldest byte is always a line's first. The caller locks: one mutex around put and take, under
// which only the copy in or out runs. Platform-independent; tests/platform/test_platform_log_ring.c.
#pragma once

#include "wl/base/base.h"

typedef struct WlLogRing {
    char *buf;
    uint32_t cap, mask;
    uint32_t head, tail;   // free-running byte indices: the next byte to take, the next to put
    uint32_t lines;        // lines put
    uint32_t dropped;      // lines dropped (the ring full): not put, or given way (put_newest)
    uint32_t dropped_bytes;
} WlLogRing;

// `cap` a power of two of at least 64 bytes; `storage` holds cap bytes. WL_ERR_ARG otherwise.
WlResult wl_log_ring_init(WlLogRing *ring, void *storage, uint32_t cap);
// Appends text[0..len) and a '\n': false (and counted as dropped) when the line does not fit.
bool wl_log_ring_put(WlLogRing *ring, const char *text, uint32_t len);
// Appends it as put does; when it does not fit, the oldest whole lines give way first (each
// counted as dropped). False only for a line longer than the ring (dropped).
bool wl_log_ring_put_newest(WlLogRing *ring, const char *text, uint32_t len);
// Copies out up to `max` of the oldest bytes, whole lines (a line longer than `max` in pieces);
// returns how many.
uint32_t wl_log_ring_take(WlLogRing *ring, char *out, uint32_t max);
// Bytes waiting.
uint32_t wl_log_ring_used(const WlLogRing *ring);
// The ring's bytes moved into `storage` (cap bytes, a power of two of at least 64 and at least the
// bytes waiting), in order, its counts kept; the old storage is the caller's again. WL_ERR_ARG
// otherwise (the ring unchanged).
WlResult wl_log_ring_move(WlLogRing *ring, void *storage, uint32_t cap);
