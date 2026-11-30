// SPDX-License-Identifier: MIT
// The packet runtime's store of program and map lists (gx_pkt.h): free of libogc, the console's and the host's alike.
#include "wl/platform/gx_pkt.h"

#include <stdlib.h>
#include <string.h>

#include "wl/platform/platform.h"

uint64_t wl_pkt_hash(const uint8_t *b, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    uint32_t i;

    for (i = 0; i < n; i++) {
        h = (h ^ b[i]) * 1099511628211ull;
    }
    return h ^ (uint64_t)n << 40;
}

void wl_pkt_store_init(WlPktStore *s, uint32_t cap_bytes) {
    memset(s, 0, sizeof *s);
    s->cap = cap_bytes;
}

static unsigned bucket_of(uint64_t h) {
    return (unsigned)((h ^ h >> 29 ^ h >> 47) & (WL_PKT_BUCKETS - 1u));
}

WlPktList *wl_pkt_list_intern(WlPktStore *s, const uint8_t *bytes, uint32_t n, unsigned kind) {
    const uint64_t h = wl_pkt_hash(bytes, n);
    const unsigned b = bucket_of(h);
    const unsigned k = kind != 0u ? 1u : 0u;
    WlPktList *l;
    void *mem;

    if (n == 0u || (n & 31u) != 0u) {
        return NULL;
    }
    for (l = s->bucket[b]; l != NULL; l = l->next) {
        if (l->hash == h && l->bytes == n && l->kind == k && memcmp(l->data, bytes, n) == 0) {
            l->refs++;
            s->st.shared[k]++;
            return l;
        }
    }
    if (s->bytes + n + (uint32_t)sizeof *l > s->cap) {
        s->st.refused_cap++;
        return NULL;
    }
    l = (WlPktList *)calloc(1, sizeof *l);
    mem = l != NULL ? aligned_alloc(32, n) : NULL;
    if (mem == NULL) {
        free(l);
        s->st.refused_memory++;
        return NULL;
    }
    memcpy(mem, bytes, n);
    // (written back toward memory once, not waited for: the sync is the next wl_gpu_buffer_sync's, paid at a segment's entry)
    wl_gpu_buffer_commit_nosync(mem, n);
    l->hash = h, l->data = (uint8_t *)mem, l->bytes = n, l->refs = 1, l->kind = (uint8_t)k;
    l->next = s->bucket[b], s->bucket[b] = l;
    s->bytes += n + (uint32_t)sizeof *l;
    s->st.peak_bytes = s->bytes > s->st.peak_bytes ? s->bytes : s->st.peak_bytes;
    s->st.made[k]++, s->st.lists[k]++, s->st.bytes[k] += n;
    return l;
}

void wl_pkt_list_unref(WlPktStore *s, WlPktList *l, uint32_t now) {
    WlPktList **pp;

    if (l == NULL || l->refs == 0u || --l->refs != 0u) {
        return;
    }
    for (pp = &s->bucket[bucket_of(l->hash)]; *pp != NULL && *pp != l; pp = &(*pp)->next) {
    }
    if (*pp == l) {
        *pp = l->next;
    }
    s->bytes -= l->bytes + (uint32_t)sizeof *l;
    s->st.lists[l->kind]--, s->st.bytes[l->kind] -= l->bytes;
    // (C1: GX may read it until it has retired the frame that last called it, and at the latest the frame current now)
    l->frame = l->frame < now ? now : l->frame;
    l->next = s->retire, s->retire = l;
    s->st.given_up++, s->st.retiring++, s->st.retiring_bytes += l->bytes;
}

void wl_pkt_store_drain(WlPktStore *s, bool all) {
    WlPktList **pp = &s->retire;

    while (*pp != NULL) {
        WlPktList *l = *pp;
        if (all || wl_gx_frame_retired(l->frame)) {
            *pp = l->next;
            s->st.freed++, s->st.retiring--, s->st.retiring_bytes -= l->bytes;
            free(l->data);
            free(l);
        } else {
            pp = &l->next;
        }
    }
}

void wl_pkt_store_stats(const WlPktStore *s, WlPktStoreStats *out) {
    *out = s->st;
}
