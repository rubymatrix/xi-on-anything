// SPDX-License-Identifier: MIT
// The log file's ring (log_ring.h).
#include "wl/platform/log_ring.h"

#include <string.h>

WlResult wl_log_ring_init(WlLogRing *ring, void *storage, uint32_t cap) {
    if (ring == NULL || storage == NULL || cap < 64u || (cap & (cap - 1u)) != 0u) {
        return WL_ERR_ARG;
    }
    memset(ring, 0, sizeof *ring);
    ring->buf = storage;
    ring->cap = cap;
    ring->mask = cap - 1u;
    return WL_OK;
}

uint32_t wl_log_ring_used(const WlLogRing *ring) {
    return ring->tail - ring->head;
}

// bytes in at the tail, across the end of the storage when they must be
static void ring_copy_in(WlLogRing *ring, const char *src, uint32_t n) {
    uint32_t at = ring->tail & ring->mask;
    uint32_t first = ring->cap - at < n ? ring->cap - at : n;
    memcpy(ring->buf + at, src, first);
    memcpy(ring->buf, src + first, n - first);
    ring->tail += n;
}

bool wl_log_ring_put(WlLogRing *ring, const char *text, uint32_t len) {
    if (len + 1u > ring->cap - wl_log_ring_used(ring) || len >= ring->cap) {
        ring->dropped++;
        ring->dropped_bytes += len + 1u;
        return false;
    }
    ring_copy_in(ring, text, len);
    ring_copy_in(ring, "\n", 1u);
    ring->lines++;
    return true;
}

// the oldest line's bytes, its '\n' included (all that waits when none ends: not seen)
static uint32_t oldest_line(const WlLogRing *ring) {
    uint32_t used = wl_log_ring_used(ring);
    uint32_t at = ring->head & ring->mask;
    uint32_t first = ring->cap - at < used ? ring->cap - at : used;
    const char *nl = memchr(ring->buf + at, '\n', first);
    if (nl != NULL) {
        return (uint32_t)(nl - (ring->buf + at)) + 1u;
    }
    nl = memchr(ring->buf, '\n', used - first);
    return nl != NULL ? first + (uint32_t)(nl - ring->buf) + 1u : used;
}

bool wl_log_ring_put_newest(WlLogRing *ring, const char *text, uint32_t len) {
    if (len >= ring->cap) {
        ring->dropped++;
        ring->dropped_bytes += len + 1u;
        return false;
    }
    while (len + 1u > ring->cap - wl_log_ring_used(ring)) {
        uint32_t k = oldest_line(ring);
        ring->head += k;
        ring->dropped++;
        ring->dropped_bytes += k;
    }
    return wl_log_ring_put(ring, text, len);
}

uint32_t wl_log_ring_take(WlLogRing *ring, char *out, uint32_t max) {
    uint32_t used = wl_log_ring_used(ring);
    uint32_t n = used > max ? max : used;
    uint32_t at = ring->head & ring->mask;
    uint32_t first = ring->cap - at < n ? ring->cap - at : n;
    memcpy(out, ring->buf + at, first);
    memcpy(out + first, ring->buf, n - first);
    if (n < used) {
        // whole lines: back to the last '\n' (the bytes after it stay, the next take's first line)
        uint32_t whole = n;
        while (whole > 0u && out[whole - 1u] != '\n') {
            whole--;
        }
        n = whole != 0u ? whole : n; // (a line longer than `max`: in pieces)
    }
    ring->head += n;
    return n;
}

WlResult wl_log_ring_move(WlLogRing *ring, void *storage, uint32_t cap) {
    uint32_t used = ring != NULL ? wl_log_ring_used(ring) : 0u;
    if (ring == NULL || storage == NULL || cap < 64u || (cap & (cap - 1u)) != 0u || cap < used) {
        return WL_ERR_ARG;
    }
    char *to = storage;
    uint32_t at = ring->head & ring->mask;
    uint32_t first = ring->cap - at < used ? ring->cap - at : used;
    memcpy(to, ring->buf + at, first);
    memcpy(to + first, ring->buf, used - first);
    ring->buf = to;
    ring->cap = cap;
    ring->mask = cap - 1u;
    ring->head = 0;
    ring->tail = used;
    return WL_OK;
}
