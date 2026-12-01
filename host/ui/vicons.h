/*
 * Status icons drawn from vectors (vicons.c). The game's 32x32 buff and
 * debuff icons are redrawn at any size from our own templates (an orb, a
 * sword, an arrow, a word), so they stay sharp at any interface size.
 * Icons are recognised as the game uploads them. Those without a template
 * are left alone.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Reads a file by its path in the install ("FTABLE.DAT",
 * "ROM/119/57.DAT"). Returns the whole file, malloc'd, or NULL.
 */
typedef uint8_t *(*ViconsRead)(const char *rel, size_t *size);

/*
 * With NULL, or if never called, no icon is replaced. The install is read
 * at the first icon.
 */
void vicons_init(ViconsRead read);

/*
 * A d3d8 texture source (d3d8_set_texture_source). If level0 (w x h,
 * D3DFORMAT format, rows pitch bytes apart) is a status icon with a
 * template, returns its vector drawing, *size x *size, malloc'd as
 * A8R8G8B8 (B G R A in memory). Else NULL.
 */
uint8_t *vicons_texture(uint32_t w, uint32_t h, uint32_t format,
			const uint8_t *level0, uint32_t pitch, uint32_t *size);

/*
 * For tests and tools. vicons_svg writes status id's template as an SVG
 * document into buf (0 if it has none). vicons_rasterize draws an SVG at
 * size x size as straight-alpha RGBA, malloc'd (NULL on failure).
 */
int vicons_svg(uint32_t id, char *buf, size_t n);
uint8_t *vicons_rasterize(const char *svg, int size);
