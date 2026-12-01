/*
 * The launcher's font: DejaVu Sans (DejaVu-LICENSE.txt) packed as font.bin
 * and linked into the launcher's data by font_bin.S.
 *
 * font.bin, numbers big-endian:
 * - "XILF", version 1, the ascent, the descent, the glyph count
 *   (XI_LFONT_COUNT + 2), then the atlas's width and height (u16 each).
 * - 10 bytes a glyph: its code's first nibble (u16); x, y, w, h in the
 *   atlas; left and top from the pen at the line's top (signed); the
 *   advance; 0.
 * - The code: each glyph's 4-bit coverage, row by row, as a run-length code
 *   of nibbles, high nibble first. 1..15 is a texel; 0 then n is n + 1 zero
 *   texels.
 *
 * A font appended to a file ends with a trailer: font.bin, its length (u32),
 * "XILF".
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define XI_LFONT_FIRST 32
/* ASCII 32..126, then the disc (rounded corners) and the solid block. */
#define XI_LFONT_COUNT 95
#define XI_LFONT_DISC XI_LFONT_COUNT
#define XI_LFONT_BLOCK (XI_LFONT_COUNT + 1)
#define XI_LFONT_HEAD 12
#define XI_LFONT_REC 10

/* font.bin's bytes, linked in by font_bin.S. */
extern const uint8_t xi_lfont_bin[], xi_lfont_bin_end[];

struct XiLGlyph {
	uint16_t code; /* the first nibble of its code */
	uint8_t x, y, w, h; /* in the atlas */
	int8_t left, top; /* from the pen at the line's top */
	uint8_t advance;
};

struct XiLFont {
	int ascent, descent;
	int atlas_w, atlas_h;
	struct XiLGlyph glyphs[XI_LFONT_COUNT + 2];
	const uint8_t *code;
	uint32_t code_bytes;
};

/*
 * font.bin's bytes into f; f->code points into them. Returns 0 when they are
 * not a font this launcher reads: a glyph outside the atlas, or a code
 * outside the bytes.
 */
int xi_lfont_parse(struct XiLFont *f, const uint8_t *bin, size_t n);
/*
 * A file's last 8 bytes: the font's length when they are a trailer, else 0.
 * The font starts at file_size - 8 - that.
 */
uint32_t xi_lfont_trailer(const uint8_t tail[8], uint32_t file_size);
/*
 * Glyph i's texels, each nonzero one (v 1..15) through put. Returns 0 if its
 * code runs past the bytes.
 */
int xi_lfont_glyph(const struct XiLFont *f, int i,
		   void (*put)(void *user, int x, int y, unsigned int v),
		   void *user);
