/*
 * The characters' own arrays: what a back end does with a draw's indices and
 * arrays before the device sees them, apart from gfx_gx.c so that
 * tests/wii_gxchars_test.c runs the same code on the host and on big-endian
 * PowerPC. The game's indices are its index buffer's little-endian 16-bit
 * words; the arrays hold the host's words (a float's bits).
 */
#pragma once
#include <stdint.h>
#include <string.h>

/*
 * n little-endian 16-bit indices as the host's 32-bit ones, and their least and
 * largest (0 and 0 for none)
 */
static inline void gfx_native_indices(const uint8_t *le16, uint32_t n,
				      uint32_t *out, uint32_t *lo, uint32_t *hi)
{
	uint32_t a = 0xFFFFFFFFu, b = 0;

	for (uint32_t i = 0; i < n; ++i) {
		uint32_t v = (uint32_t)le16[2 * i] | (uint32_t)le16[2 * i + 1]
							     << 8;
		out[i] = v;
		a = v < a ? v : a;
		b = v > b ? v : b;
	}
	*lo = n ? a : 0, *hi = n ? b : 0;
}

/* the box (lo[3], hi[3]) of positions lo..hi (three words a vertex) */
static inline void gfx_native_box(const uint32_t *pos, uint32_t lo, uint32_t hi,
				  float box[6])
{
	box[0] = box[1] = box[2] = 1e30f;
	box[3] = box[4] = box[5] = -1e30f;
	for (uint32_t v = lo; v <= hi; ++v)
		for (int c = 0; c < 3; ++c) {
			float f;

			memcpy(&f, &pos[3 * v + c], 4);
			box[c] = f < box[c] ? f : box[c];
			box[3 + c] = f > box[3 + c] ? f : box[3 + c];
		}
}

static inline void gfx_native_le32(uint8_t *o, uint32_t w)
{
	o[0] = (uint8_t)w, o[1] = (uint8_t)(w >> 8), o[2] = (uint8_t)(w >> 16),
	o[3] = (uint8_t)(w >> 24);
}

/*
 * vertices lo..hi of the arrays as the guest's (FVF XYZ | NORMAL | TEX1: 32
 * bytes each, little-endian floats) from out, and the n indices less lo as
 * little-endian 16-bit words from idx_out (the fallback's draw: the device
 * converts the guest's bytes as ever)
 */
static inline void gfx_native_guest(const uint32_t *pos, const uint32_t *nrm,
				    const uint32_t *tex, uint32_t lo,
				    uint32_t hi, const uint32_t *idx,
				    uint32_t n, uint8_t *out, uint8_t *idx_out)
{
	for (uint32_t v = lo; v <= hi; ++v) {
		uint8_t *o = out + 32 * (v - lo);

		for (int c = 0; c < 3; ++c) {
			gfx_native_le32(o + 4 * c, pos[3 * v + c]);
			gfx_native_le32(o + 12 + 4 * c, nrm[3 * v + c]);
		}
		gfx_native_le32(o + 24, tex[2 * v]);
		gfx_native_le32(o + 28, tex[2 * v + 1]);
	}
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t k = idx[i] - lo;

		idx_out[2 * i] = (uint8_t)k;
		idx_out[2 * i + 1] = (uint8_t)(k >> 8);
	}
}

/* 1 while host/gxworld.c's zone body draws; weak, a build may leave it out */
extern int gxworld_in_body;
#pragma weak gxworld_in_body
