/*
 * Arithmetic shared by host/uifast.c and its tests.
 *
 * KmItem::Proc's tail: after its three guest calls the function loops over a
 * container's 81 slots and counts the empty ones:
 *
 *     for slot 0..0x50: p = slot's item (slot 0: an empty word becomes
 *                       0xffff, its +4 0); if (p && p[0x28] & 1) clear it
 *     count = the words of slots 1..n-1 that are 0, n the size byte
 *
 * The item table is guest memory at base + 0x9868, 81 slots of 0x2c bytes per
 * container, little-endian on every host, with 32-bit wrapping address
 * arithmetic. A struct KmWin is a window of guest memory (all of it, or the dry
 * check's copy of the 18 containers); an access outside it is refused.
 */
#pragma once
#include <stdint.h>
#include <string.h>

struct KmWin {
	uint8_t *p; /* the byte of guest address lo */
	uint32_t lo; /* the first guest address the window holds */
	uint32_t len; /* its length (the live memory: 0xffffffff) */
};

static inline uint8_t *km_at(const struct KmWin *w, uint32_t a, uint32_t n)
{
	uint32_t o = a - w->lo;

	return a >= w->lo && o <= w->len && n <= w->len - o ? w->p + o : NULL;
}
static inline uint16_t km_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}
static inline uint32_t km_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}
static inline void km_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}
static inline void km_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16),
	p[3] = (uint8_t)(v >> 24);
}

#ifndef FFXI_OFFSET_KM_TABLE
#define FFXI_OFFSET_KM_TABLE 0x9868u
#endif
#ifndef FFXI_OFFSET_KM_TABLE1
#define FFXI_OFFSET_KM_TABLE1 0x9894u
#endif
#ifndef FFXI_OFFSET_KM_SIZES
#define FFXI_OFFSET_KM_SIZES 0x19891u
#endif
#ifndef FFXI_OFFSET_KM_SERIAL
#define FFXI_OFFSET_KM_SERIAL 0x198c8u
#endif

enum {
	KM_SLOTS = 0x51, /* the loop's count (cmp al, 0x51) */
	/* the first container's slot 0, from the item index's base */
	KM_ITEM_BYTES = 0x2c,
	KM_TABLE = FFXI_OFFSET_KM_TABLE,
	KM_TABLE1 = FFXI_OFFSET_KM_TABLE1, /* its slot 1 (f_100eba10's start) */
	/*
	 *  the sizes' bytes, from the base (f_100eba80: base + cont +
	 *  this)
	 */
	KM_SIZES = FFXI_OFFSET_KM_SIZES,
	KM_CONTS = 18, /* the containers OnCalc runs */
	/* the index's update count (f_1021d990) */
	KM_SERIAL = FFXI_OFFSET_KM_SERIAL,
};

/* f_100eb5d0's address of a slot, in the translation's 32-bit arithmetic */
static inline uint32_t km_item_addr(uint32_t base, uint32_t cont, uint32_t slot)
{
	uint32_t i = cont * 9u;

	i = i * 9u + (slot & 0xffu);
	return base + KM_TABLE + (i + (i * 5u) * 2u) * 4u;
}

/*
 * The tail's loop and count on the window: the loop over slots 0..0x50 as above
 * (every effect, in order), then the empty slots among 1..size-1. Returns 0 and
 * the count, or -1 when an access falls outside the window (nothing is promised
 * about what the loop wrote then: the caller's window is a copy).
 */
static inline int km_tail(const struct KmWin *w, uint32_t base, uint32_t cont,
			  uint32_t size, uint32_t *count)
{
	/* (f_100eb5d0 returns 0 for every slot and f_100eba10 returns -1) */
	if (!base) {
		*count = 0xffffffffu;
		return 0;
	}
	for (uint32_t s = 0; s < KM_SLOTS; ++s) {
		uint8_t *p =
			km_at(w, km_item_addr(base, cont, s), KM_ITEM_BYTES);
		if (!p)
			return -1;
		if (km_le16(p) == 0) {
			if (s != 0)
				continue;
			km_put32(p + 4, 0);
			km_put16(p, 0xffff);
		}
		uint32_t f = km_le32(p + 0x28);

		if (f & 1u)
			km_put32(p + 0x28, f & ~1u);
	}
	uint32_t n = 0;
	/* 33 * 3 * 9 * 4 bytes a container: the same 81 slots of 0x2c. */
	uint32_t a = base + KM_TABLE1 + cont * 3564u;

	for (uint32_t bl = 1; bl < size; ++bl, a += KM_ITEM_BYTES) {
		const uint8_t *p = km_at(w, a, 2);

		if (!p)
			return -1;
		if (km_le16(p) == 0)
			n++;
	}
	*count = n;
	return 0;
}

/*
 * The world matrix f_10086900 sets before it looks at its string: f_100279b0's
 * identity, then f_10027cf0's three words of the position at +0x30. Sixteen
 * words, as the guest's floats' bits. pos is the three words of the vector.
 */
static inline void n2_matrix(uint32_t out[16], const uint32_t pos[3])
{
	memset(out, 0, 16 * sizeof(out[0]));
	out[0] = out[5] = out[10] = out[15] = 0x3f800000u;
	out[12] = pos[0];
	out[13] = pos[1];
	out[14] = pos[2];
}
