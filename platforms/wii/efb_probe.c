/* SPDX-License-Identifier: MIT */
/*
 * The EFB's rows on a console (FFXI_GX_EFBPROBE=1, at gfx_init): a quad over
 * all 640 by 528 of the EFB drawn green over a red clear under each depth
 * set-up, and the first row that is not green read back from a strip copied
 * out, with the depth written there. Made for the bottom rows of the game's
 * 512x512 world target, which a console (not Dolphin) left unwritten below row
 * 480 for draws and clears with the depth test on.
 */
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <gccore.h>
#include <ogc/cache.h>

#include "wl/platform/platform.h"

#define PROBE_W 16u
#define PROBE_H 528u
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/*
 * (an RGBA8 texture's texel: 4x4 tiles of 64 bytes, the AR half then the GB
 * half)
 */
static void texel(const uint8_t *t, uint32_t w, uint32_t x, uint32_t y,
		  uint8_t px[4])
{
	const uint8_t *tile = t + ((y >> 2) * (w >> 2) + (x >> 2)) * 64u;
	uint32_t i = ((y & 3u) << 2 | (x & 3u)) * 2u;

	px[3] = tile[i], px[0] = tile[i + 1], px[1] = tile[32 + i],
	px[2] = tile[33 + i];
}

static void clear_all(void *scratch)
{
	GXColor red = { 255, 0, 0, 255 };

	/*
	 * (the whole EFB red with the farthest depth: a copy that clears, its
	 * picture halved into the scratch)
	 */
	GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaUpdate(GX_TRUE);
	GX_SetCopyClear(red, 0x00FFFFFFu);
	GX_SetTexCopySrc(0, 0, 640, PROBE_H);
	GX_SetTexCopyDst(320, PROBE_H / 2u, GX_TF_RGBA8, GX_TRUE);
	GX_CopyTex(scratch, GX_TRUE);
	GX_PixModeSync();
	GX_DrawDone();
}

static void draw_quad(uint32_t vh)
{
	Mtx44 proj;
	Mtx id;

	guOrtho(proj, 0.0f, (f32)vh, 0.0f, 640.0f, 0.0f, 1.0f);
	GX_LoadProjectionMtx(proj, GX_ORTHOGRAPHIC);
	guMtxIdentity(id);
	GX_LoadPosMtxImm(id, GX_PNMTX0);
	GX_SetCurrentMtx(GX_PNMTX0);
	GX_SetViewport(0.0f, 0.0f, 640.0f, (f32)vh, 0.0f, 1.0f);
	GX_SetScissor(0, 0, 640, PROBE_H);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT7, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT7, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetNumTexGens(0);
	GX_SetNumIndStages(0);
	GX_SetTevDirect(GX_TEVSTAGE0);
	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_VTX, GX_SRC_VTX,
		       GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL,
		       GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZTexture(GX_ZT_DISABLE, GX_TF_Z8, 0);
	GX_Begin(GX_QUADS, GX_VTXFMT7, 4);
	GX_Position3f32(0.0f, 0.0f, -0.5f);
	GX_Color4u8(0, 255, 0, 255);
	GX_Position3f32(640.0f, 0.0f, -0.5f);
	GX_Color4u8(0, 255, 0, 255);
	GX_Position3f32(640.0f, (f32)PROBE_H, -0.5f);
	GX_Color4u8(0, 255, 0, 255);
	GX_Position3f32(0.0f, (f32)PROBE_H, -0.5f);
	GX_Color4u8(0, 255, 0, 255);
	GX_End();
	GX_DrawDone();
}

/* the strip's colour and depth out of the EFB (x 64..79, every row) */
static void read_strip(uint8_t *colour, uint8_t *depth)
{
	const uint32_t bytes = PROBE_W * PROBE_H * 4u;

	GX_SetTexCopySrc(64, 0, PROBE_W, PROBE_H);
	GX_SetTexCopyDst(PROBE_W, PROBE_H, GX_TF_RGBA8, GX_FALSE);
	DCInvalidateRange(colour, bytes);
	GX_CopyTex(colour, GX_FALSE);
	GX_PixModeSync();
	GX_SetTexCopyDst(PROBE_W, PROBE_H, GX_TF_Z24X8, GX_FALSE);
	DCInvalidateRange(depth, bytes);
	GX_CopyTex(depth, GX_FALSE);
	GX_PixModeSync();
	GX_DrawDone();
	DCInvalidateRange(colour, bytes);
	DCInvalidateRange(depth, bytes);
}

void xi_efb_probe(void (*log)(const char *fmt, ...))
{
	static const struct {
		const char *name;
		u8 test, func, update, early, fmt;
		uint32_t vh;
	} v[] = {
		{ "depth off", GX_FALSE, GX_ALWAYS, GX_FALSE, GX_TRUE,
		  GX_PF_RGBA6_Z24, PROBE_H },
		{ "depth ALWAYS+write, early", GX_TRUE, GX_ALWAYS, GX_TRUE,
		  GX_TRUE, GX_PF_RGBA6_Z24, PROBE_H },
		{ "depth ALWAYS+write, late", GX_TRUE, GX_ALWAYS, GX_TRUE,
		  GX_FALSE, GX_PF_RGBA6_Z24, PROBE_H },
		{ "depth LEQUAL+write, late", GX_TRUE, GX_LEQUAL, GX_TRUE,
		  GX_FALSE, GX_PF_RGBA6_Z24, PROBE_H },
		{ "depth test, no write", GX_TRUE, GX_LEQUAL, GX_FALSE,
		  GX_FALSE, GX_PF_RGBA6_Z24, PROBE_H },
		{ "depth ALWAYS+write, RGB8_Z24", GX_TRUE, GX_ALWAYS, GX_TRUE,
		  GX_TRUE, GX_PF_RGB8_Z24, PROBE_H },
		{ "depth off, viewport 480", GX_FALSE, GX_ALWAYS, GX_FALSE,
		  GX_TRUE, GX_PF_RGBA6_Z24, 480u },
		{ "depth ALWAYS+write, viewport 480", GX_TRUE, GX_ALWAYS,
		  GX_TRUE, GX_TRUE, GX_PF_RGBA6_Z24, 480u },
	};
	const uint32_t bytes = PROBE_W * PROBE_H * 4u;
	uint8_t *colour = memalign(32, bytes);
	uint8_t *depth = memalign(32, bytes);
	void *scratch = memalign(32, 320u * (PROBE_H / 2u) * 4u);

	if (!colour || !depth || !scratch) {
		log("[efb] probe: no memory\n");
		free(colour);
		free(depth);
		free(scratch);
		return;
	}
	for (uint32_t i = 0; i < ARRAY_SIZE(v); i++) {
		GX_SetPixelFmt(v[i].fmt, GX_ZC_LINEAR);
		clear_all(scratch);
		GX_SetZMode(v[i].test, v[i].func, v[i].update);
		GX_SetZCompLoc(v[i].early);
		GX_SetColorUpdate(GX_TRUE);
		GX_SetAlphaUpdate(GX_TRUE);
		draw_quad(v[i].vh);
		read_strip(colour, depth);
		/*
		 * (rows by what they hold: the runs of green and of anything
		 * else, and the depth at a few rows)
		 */
		char runs[160];
		size_t n = 0;
		int last = -1;
		uint32_t start = 0;

		for (uint32_t y = 0; y <= PROBE_H; y++) {
			int green = -1;

			if (y < PROBE_H) {
				uint8_t px[4];

				texel(colour, PROBE_W, 3, y, px);
				green = px[1] > 200 && px[0] < 60;
			}
			if (green != last) {
				if (last != -1 && n + 24 < sizeof(runs))
					n += (size_t)snprintf(
						runs + n, sizeof(runs) - n,
						" %u-%u %s", start, y - 1,
						last ? "green" : "not");
				last = green;
				start = y;
			}
		}
		uint8_t d[4][4];
		static const uint32_t rows[4] = { 100, 470, 490, 520 };

		for (int k = 0; k < 4; k++)
			texel(depth, PROBE_W, 3, rows[k], d[k]);
		log("[efb] %s:%s; depth at rows 100/470/490/520 %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x\n",
		    v[i].name, runs, d[0][0], d[0][1], d[0][2], d[1][0],
		    d[1][1], d[1][2], d[2][0], d[2][1], d[2][2], d[3][0],
		    d[3][1], d[3][2]);
	}
	free(colour);
	free(depth);
	free(scratch);
	GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
	GX_SetZTexture(GX_ZT_DISABLE, GX_TF_Z8, 0);
	GX_SetZCompLoc(GX_TRUE);
	/* (xiwl's record of GX's state no longer holds) */
	wl_gx_invalidate_shadow();
}
