/*
 * Reads the game's own UI art straight from the install's DATs: images
 * (window frames, fonts, the lobby's logo and buttons), the sprite sheets
 * that cut them up, and window frames laid out at any size. Screens
 * host64 draws before the game runs (sign-in) use it to match the game.
 *
 * A DAT is a list of chunks: name[4], u32 (type in bits 0-6, size in
 * 16-byte units in bits 7-25), 8 bytes of padding, then the payload.
 *   type 0x20, an image: u8 flag, category[8] ("menu    "), name[8], a
 *     BITMAPINFOHEADER, then DXT1/3/5 (FourCC stored reversed, blocks 12
 *     bytes after it), 8-bit (a 256-entry BGRA palette, then indices) or
 *     32-bit BGRA. Rows top-down. Alpha is PS2-style: 0x80 is opaque.
 *   type 0x31, a sprite sheet: name[16], u8 textures, that many
 *     category+name[16], u16 sprites. Each sprite is u8 parts. Each part
 *     is 45 bytes, then the category+name[16] of its image:
 *       i16 x, y per vertex (TL, TR, BL, BR), i16 uv width, height, u, v
 *       (texels, wrapping), u8 pad, RGBA per vertex (0x80 = 1.0, so the
 *       lobby buttons' 96,96,127 is the menus' blue), u8 mode[4].
 *   type 0x30, a menu layout (window positions and their sprites). Not
 *     read yet.
 *
 * Text uses the game's "font/moji" (1.DAT): 16-pixel cells, 64 per row,
 * in character-code order from the space (ASCII, then more). Each glyph
 * sits at the left of its cell. Advances are measured here from alpha.
 *
 * Where things are (ROM/0): 1.DAT has the fonts and menu icons, 2.DAT
 * the lobby ("lobbyps2": 512x448 screen space, centred), 14.DAT..21.DAT
 * window themes 1-8 ("win00").
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct DatFile {
	uint8_t *data;
	size_t size;
} DatFile;

/* Reads the whole file into memory. 0 if it cannot be read. */
int dat_read(const char *host_path, DatFile *f);
void dat_free(DatFile *f);

typedef struct DatImage {
	uint32_t w, h;
	uint8_t *rgba; /* w * h * 4, RGBA, alpha 0..255 (the file's 0..0x80, doubled) */
} DatImage;

/*
 * Decodes the image category/name (case-insensitive, unpadded: "menu",
 * "corner"). 0 if it is missing or its format is not supported.
 */
int dat_image(const DatFile *f, const char *category, const char *name,
	      DatImage *out);
void dat_image_free(DatImage *img);

typedef struct DatPart {
	int16_t x[4], y[4]; /* TL, TR, BL, BR */
	int16_t uw, uh, u, v; /* texels u, v to u + uw, v + uh */
	uint8_t color[4][4]; /* per vertex, R G B A, 0x80 = 1.0 */
	uint8_t mode[4];
	char category[9], name[9]; /* the image, lowercase, unpadded */
} DatPart;

typedef struct DatSprite {
	uint32_t nparts;
	DatPart *parts;
} DatSprite;

typedef struct DatSheet {
	char name[9];
	uint32_t nsprites;
	DatSprite *sprites;
	DatPart *all; /* every part, sprite by sprite */
} DatSheet;

/* The sprite sheet name ("win00", "lobbyps2"). 0 if missing or bad. */
int dat_sheet(const DatFile *f, const char *name, DatSheet *out);
void dat_sheet_free(DatSheet *s);

/* One textured quad, axis-aligned: the unit the screens draw. */
typedef struct UiQuad {
	float x0, y0, x1, y1; /* pixels */
	float u0, v0, u1, v1; /* texels of the image; past its size they wrap */
	uint8_t color[4]
		     [4]; /* RGBA per vertex (TL, TR, BL, BR), 255 = 1.0: multiplies the texel */
	const char *image; /* the DatPart's name */
	float skew; /* top edge shifted this many pixels right, for italics */
	uint8_t shape; /* 1: use only the image's alpha, coloured by color */
	uint8_t blend; /* UI_BLEND_*: how it combines with what is under it */
} UiQuad;

/*
 * How a quad blends, matching the PS2 blend of the sheets' modes
 * ([1,0,1,1], [1,0,2,1], [1,2,0,1]): alpha over, added, or subtracted.
 */
enum {
	UI_BLEND_ALPHA,
	UI_BLEND_ADD,
	UI_BLEND_SUBTRACT,
};

/* A sheet part's blend, from its mode */
int ui_part_blend(const DatPart *p);

enum {
	UI_WINDOW_QUADS = 9,
};

/*
 * Lays out a window from a theme's "win00" sheet at x, y, w by h pixels,
 * scale pixels per texel. It uses the background (sprite 0, or 9 when
 * focused, with the theme's shading) and eight frame pieces (sprites 1-8:
 * corners 24 texels square, edges 5 thick). Edges and background tile
 * rather than stretch. The frame is drawn untinted, since the sheet's
 * colours are not how the game draws it. Returns the number of quads
 * written to out[UI_WINDOW_QUADS], or 0 if the sheet is not a theme.
 */
unsigned ui_window(const DatSheet *win00, float x, float y, float w, float h,
		   float scale, int focused, UiQuad *out);

/*
 * A sheet sprite's parts as quads, scaled by scale and moved to origin
 * (lobby coordinates are relative to the screen centre). Parts that are
 * not axis-aligned rectangles are skipped. Returns the number written,
 * at most max.
 */
unsigned ui_sprite(const DatSprite *s, float origin_x, float origin_y,
		   float scale, UiQuad *out, unsigned max);

/* ASCII text in the game's font. */
typedef struct UiFont {
	const char *image; /* the atlas's name in the quads: "moji" */
	uint8_t cell; /* 16 */
	uint8_t advance[95]; /* ' '..'~': pixels to the next glyph at scale 1 */
} UiFont;

/* Metrics of a decoded "moji". 0 if it is not that atlas. */
int ui_font(const DatImage *moji, UiFont *f);
float ui_text_width(const UiFont *f, const char *s, float scale);
/*
 * Lays out s at x, y (top of its line, font->cell * scale tall) in rgba,
 * one quad per glyph, at most max. Non-ASCII characters are skipped.
 */
unsigned ui_text(const UiFont *f, const char *s, float x, float y, float scale,
		 const uint8_t rgba[4], UiQuad *out, unsigned max);

/*
 * The menus' small bold italic letters, "font/font" (1.DAT), used for the
 * Config pages' captions and buttons. A glyph is at u, v, w by h in the
 * texture and sits v - top below the top of its line. Each advances its
 * width minus one. A space, or a missing character, advances 4.
 */
typedef struct UiGlyph {
	char c;
	uint8_t u, v, w, h, top;
} UiGlyph;

const UiGlyph *ui_menu_glyph(char c);
int ui_menu_text_width(const char *s); /* texels */
