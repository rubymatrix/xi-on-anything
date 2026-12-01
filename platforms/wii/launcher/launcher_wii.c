/*
 * The launcher's menus, drawn with GX into the program's one framebuffer,
 * the text console's. The font comes from the program's data. Wii Remotes
 * (pointer, D-pad, buttons) and their Classic Controllers are read through
 * WPAD. Nothing is given back here but GX, which the game sets up again
 * from scratch after the jump.
 */
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <gccore.h>
#include <wiiuse/wpad.h>

#include "launcher_app.h"
#include "launcher_font.h"

#define XL_KEY 0x223660FFu
#define C_BG_TOP 0x101C33FFu
#define C_BG_BOTTOM 0x05080FFFu
#define FIFO_BYTES (256u << 10)

static struct {
	GXRModeObj *mode;
	void *xfb;
	void *fifo;
	u8 *atlas;
	struct XiLFont *font;
	GXTexObj tex;
	/*
	 * The canvas: 640, or 854 when Wii Settings say 16:9, since the TV
	 * stretches the 640 framebuffer.
	 */
	int width;
	int left; /* the 640 column's left edge in it */
} g;

/* GX's I4: 8 x 8 texel tiles of 32 bytes, 4 bytes a row, high nibble first. */
static void put4(void *user, int x, int y, unsigned int v)
{
	(void)user;
	u8 *b = g.atlas + ((y >> 3) * (g.font->atlas_w >> 3) + (x >> 3)) * 32 +
		(y & 7) * 4 + ((x & 7) >> 1);
	*b |= (u8)(x & 1 ? v : v << 4);
}

int xl_gfx_init(void)
{
	g.mode = VIDEO_GetPreferredMode(NULL);
	g.xfb = VIDEO_GetCurrentFramebuffer();
	g.font = (struct XiLFont *)malloc(sizeof(*g.font));
	if (!g.mode || !g.xfb || !g.font ||
	    !xi_lfont_parse(g.font, xi_lfont_bin,
			    (size_t)(xi_lfont_bin_end - xi_lfont_bin)))
		return 0;
	size_t abytes = (size_t)g.font->atlas_w * (size_t)g.font->atlas_h / 2u;

	g.atlas = (u8 *)memalign(32, abytes);
	g.fifo = memalign(32, FIFO_BYTES);
	if (!g.atlas || !g.fifo)
		return 0;
	memset(g.atlas, 0, abytes);
	for (int i = 0; i < XI_LFONT_COUNT + 2; ++i)
		xi_lfont_glyph(g.font, i, put4, NULL);
	DCFlushRange(g.atlas, abytes);
	memset(g.fifo, 0, FIFO_BYTES);
	DCFlushRange(g.fifo, FIFO_BYTES);
	GX_Init(g.fifo, FIFO_BYTES);
	GXRModeObj *rm = g.mode;
	GXColor clear = { 5, 8, 15, 255 };

	GX_SetViewport(0, 0, rm->fbWidth, rm->efbHeight, 0, 1);
	GX_SetScissor(0, 0, rm->fbWidth, rm->efbHeight);
	GX_SetDispCopySrc(0, 0, rm->fbWidth, rm->efbHeight);
	u32 xfb_h = GX_SetDispCopyYScale(
		GX_GetYScaleFactor(rm->efbHeight, rm->xfbHeight));
	GX_SetDispCopyDst(rm->fbWidth, (u16)xfb_h);
	GX_SetCopyFilter(rm->aa, rm->sample_pattern, GX_TRUE, rm->vfilter);
	GX_SetFieldMode(rm->field_rendering, rm->viHeight == 2 * rm->xfbHeight ?
						     GX_ENABLE :
						     GX_DISABLE);
	GX_SetPixelFmt(rm->aa ? GX_PF_RGB565_Z16 : GX_PF_RGB8_Z24,
		       GX_ZC_LINEAR);
	GX_SetDispCopyGamma(GX_GM_1_0);
	GX_SetCopyClear(clear, GX_MAX_Z24);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA,
			GX_LO_CLEAR);
	GX_SetAlphaUpdate(GX_FALSE);
	GX_SetColorUpdate(GX_TRUE);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	GX_SetNumChans(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		       GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
	/* The vertex's colour; its alpha times the atlas's coverage. */
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO,
			 GX_CC_RASC);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA,
			 GX_CA_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1,
			 GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1,
			 GX_TRUE, GX_TEVPREV);
	GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
	g.width = CONF_GetAspectRatio() == CONF_ASPECT_16_9 ? 854 : 640;
	g.left = (g.width - 640) / 2;
	Mtx44 p;
	Mtx m;

	guOrtho(p, 0, 480, 0, (f32)g.width, 0, 300);
	GX_LoadProjectionMtx(p, GX_ORTHOGRAPHIC);
	guMtxIdentity(m);
	GX_LoadPosMtxImm(m, GX_PNMTX0);
	GX_SetCurrentMtx(GX_PNMTX0);
	GX_InvVtxCache();
	GX_InvalidateTexAll();
	GX_InitTexObj(&g.tex, g.atlas, (u16)g.font->atlas_w,
		      (u16)g.font->atlas_h, GX_TF_I4, GX_CLAMP, GX_CLAMP,
		      GX_FALSE);
	GX_InitTexObjLOD(&g.tex, GX_LINEAR, GX_LINEAR, 0, 0, 0, GX_FALSE,
			 GX_FALSE, GX_ANISO_1);
	GX_LoadTexObj(&g.tex, GX_TEXMAP0);
	/* The Remotes' pointer, in a 640 x 480 screen's units. */
	WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
	WPAD_SetVRes(WPAD_CHAN_ALL, 640, 480);
	return 1;
}

/* GX idle and the picture black: the text console has the TV again. */
void xl_gfx_shutdown(void)
{
	if (g.fifo) {
		GX_DrawDone();
		GX_AbortFrame();
	}
	if (g.mode && g.xfb)
		VIDEO_ClearFrameBuffer(g.mode, g.xfb, COLOR_BLACK);
	free(g.atlas);
	free(g.font);
	free(g.fifo);
	memset(&g, 0, sizeof(g));
}

static void quad(float x0, float y0, float x1, float y1, float u0, float v0,
		 float u1, float v1, uint32_t top, uint32_t bottom)
{
	GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
	GX_Position2f32(x0, y0);
	GX_Color1u32(top);
	GX_TexCoord2f32(u0, v0);
	GX_Position2f32(x1, y0);
	GX_Color1u32(top);
	GX_TexCoord2f32(u1, v0);
	GX_Position2f32(x1, y1);
	GX_Color1u32(bottom);
	GX_TexCoord2f32(u1, v1);
	GX_Position2f32(x0, y1);
	GX_Color1u32(bottom);
	GX_TexCoord2f32(u0, v1);
	GX_End();
}

/* x in the 640 column. */
static void rect2(int x, int y, int w, int h, uint32_t top, uint32_t bottom)
{
	const struct XiLGlyph *b = &g.font->glyphs[XI_LFONT_BLOCK];
	float u = (b->x + 2) / (float)g.font->atlas_w,
	      v = (b->y + 2) / (float)g.font->atlas_h;
	quad((float)(g.left + x), (float)y, (float)(g.left + x + w),
	     (float)(y + h), u, v, u, v, top, bottom);
}

void xl_rect(int x, int y, int w, int h, int r, uint32_t c)
{
	if (r * 2 > h)
		r = h / 2;
	if (r * 2 > w)
		r = w / 2;
	if (r <= 0) {
		rect2(x, y, w, h, c, c);
		return;
	}
	rect2(x + r, y, w - 2 * r, h, c, c);
	rect2(x, y + r, r, h - 2 * r, c, c);
	rect2(x + w - r, y + r, r, h - 2 * r, c, c);
	/* The corners are the disc glyph's quarters. */
	const struct XiLGlyph *d = &g.font->glyphs[XI_LFONT_DISC];
	float aw = (float)g.font->atlas_w, ah = (float)g.font->atlas_h;
	float u0 = d->x / aw, um = (d->x + d->w / 2) / aw,
	      u1 = (d->x + d->w) / aw;
	float v0 = d->y / ah, vm = (d->y + d->h / 2) / ah,
	      v1 = (d->y + d->h) / ah;
	float X = (float)(g.left + x), Y = (float)y, R = (float)r;

	quad(X, Y, X + R, Y + R, u0, v0, um, vm, c, c);
	quad(X + w - R, Y, X + w, Y + R, um, v0, u1, vm, c, c);
	quad(X, Y + h - R, X + R, Y + h, u0, vm, um, v1, c, c);
	quad(X + w - R, Y + h - R, X + w, Y + h, um, vm, u1, v1, c, c);
}

int xl_text_width(const char *s, int big)
{
	int w = 0;

	for (; *s; ++s) {
		int c = (unsigned char)*s - XI_LFONT_FIRST;

		if (c >= 0 && c < XI_LFONT_COUNT)
			w += g.font->glyphs[c].advance;
	}
	return big ? w * 3 / 2 : w;
}

int xl_text(int x, int y, uint32_t rgba, const char *s, int big)
{
	float k = big ? 1.5f : 1.0f, pen = (float)(g.left + x);
	float aw = (float)g.font->atlas_w, ah = (float)g.font->atlas_h;

	for (; *s; ++s) {
		int c = (unsigned char)*s - XI_LFONT_FIRST;

		if (c < 0 || c >= XI_LFONT_COUNT)
			c = '?' - XI_LFONT_FIRST;
		const struct XiLGlyph *gl = &g.font->glyphs[c];

		if (gl->w) {
			float x0 = pen + gl->left * k,
			      y0 = (float)y + gl->top * k;
			quad(x0, y0, x0 + gl->w * k, y0 + gl->h * k, gl->x / aw,
			     gl->y / ah, (gl->x + gl->w) / aw,
			     (gl->y + gl->h) / ah, rgba, rgba);
		}
		pen += gl->advance * k;
	}
	return (int)(pen - (float)(g.left + x));
}

/* s cut from the left to fit w, with "..." in front. */
int xl_text_fit(int x, int y, uint32_t rgba, const char *s, int w, int right)
{
	char buf[XI_L_PATH + 4];
	const char *t = s;

	while (*t &&
	       xl_text_width(t, 0) > w - (t == s ? 0 : xl_text_width("...", 0)))
		++t;
	snprintf(buf, sizeof(buf), "%s%s", t == s ? "" : "...", t);
	int tw = xl_text_width(buf, 0);

	return xl_text(right ? x - tw : x, y, rgba, buf, 0);
}

void xl_frame_begin(const char *heading)
{
	/* The background over the whole canvas, then the title. */
	int l = g.left;

	g.left = 0;
	rect2(0, 0, g.width, 480, C_BG_TOP, C_BG_BOTTOM);
	g.left = l;
	xl_text(36, 22, XL_GOLD, "XI on Anything", 1);
	const char *right = heading ? heading : "FINAL FANTASY XI on the Wii";

	xl_text(604 - xl_text_width(right, 0), 34, heading ? XL_WHITE : XL_GREY,
		right, 0);
	rect2(36, 66, 568, 2, XL_GOLD, XL_GOLD);
}

static void draw_pointer(void);
void xl_frame_end(const char *hints)
{
	if (hints)
		xl_text(36, 446, XL_GREY, hints, 0);
	draw_pointer();
	GX_DrawDone();
	VIDEO_WaitVSync();
	GX_CopyDisp(g.xfb, GX_TRUE);
	GX_Flush();
}

/* ---- The controllers ---- */

static struct XiLRepeat g_rep;
static int g_ptr, g_px, g_py;

/*
 * Every Wii Remote's buttons and its Classic Controller's, held pointing at
 * the TV, and the first pointer on the screen.
 */
uint32_t xl_poll(void)
{
	WPAD_ScanPads();
	uint32_t held = 0;

	g_ptr = 0;
	for (int chan = 0; chan < 4; ++chan) {
		u32 type = 0;

		if (WPAD_Probe(chan, &type) != WPAD_ERR_NONE)
			continue;
		const WPADData *d = WPAD_Data(chan);

		if (!d || d->err != WPAD_ERR_NONE)
			continue;
		int classic = d->exp.type == WPAD_EXP_CLASSIC;

		held |= xi_l_buttons(d->btns_h, classic,
				     classic ? d->exp.classic.ljs.ang : 0.0f,
				     classic ? d->exp.classic.ljs.mag : 0.0f);
		if (!g_ptr && d->ir.valid) {
			/* The pointer spans 640 units; the canvas is wider. */
			g_ptr = 1;
			g_px = (int)(d->ir.x * (float)g.width / 640.0f) -
			       g.left;
			g_py = (int)d->ir.y;
		}
	}
	if (SYS_ResetButtonDown())
		held |= XI_LI_HOME;
	return xi_l_presses(&g_rep, held);
}

static void draw_pointer(void)
{
	if (!g_ptr)
		return;
	xl_rect(g_px - 5, g_py - 5, 11, 11, 5, 0x000000A0u);
	xl_rect(g_px - 3, g_py - 3, 7, 7, 3, XL_GOLD);
}

/* ---- The screens ---- */

static void draw_menu(const struct XiLauncher *l, int game_found)
{
	xl_frame_begin(NULL);
	xl_rect(XI_LM_X0 - 16, XI_LM_TOP - 14, XI_LM_X1 - XI_LM_X0 + 32,
		XI_LR_COUNT * XI_LM_PITCH + 20, 10, XL_PANEL);
	for (int r = 0; r < XI_LR_COUNT; ++r) {
		int y = XI_LM_TOP + r * XI_LM_PITCH, on = r == l->cursor,
		    en = xi_l_row_enabled(l, r);
		if (on)
			xl_rect(XI_LM_X0 - 8, y - 4, XI_LM_X1 - XI_LM_X0 + 16,
				XI_LM_PITCH - 2, 6, XL_ROW);
		uint32_t c = !en	     ? XL_DIM :
			     r == XI_LR_PLAY ? XL_GOLD :
			     on		     ? XL_WHITE :
					       0xC8CCD8FFu;
		int lw = xl_text(XI_LM_X0 + 4, y, c, xi_l_row_label(r), 0);
		char v[XI_L_PATH];

		xi_l_row_value(l, r, v, sizeof(v));
		if (v[0])
			xl_text_fit(XI_LM_X1 - 4, y,
				    en ? (on ? XL_GOLD : XL_GREY) : XL_DIM, v,
				    XI_LM_X1 - XI_LM_X0 - lw - 32, 1);
	}
	char line[XI_L_PATH + 48];

	snprintf(line, sizeof(line),
		 game_found ? "Game: %s" : "Game folder not found: %s",
		 l->s.game);
	xl_text_fit(36, 414, game_found ? XL_GREY : XL_RED, line, 568, 0);
	xl_frame_end(l->cursor == XI_LR_SERVER || l->cursor == XI_LR_REMEMBER ||
				     l->cursor == XI_LR_WIDE ||
				     (l->cursor == XI_LR_GAME && l->have_usb) ?
			     "A: Choose    Left / Right: Change    HOME: Exit" :
			     "A: Choose    HOME: Exit");
}

static void draw_keyboard(const struct XiLauncher *l)
{
	xl_frame_begin(xi_l_row_label(l->kfield));
	xl_text(XI_LK_X, 90, XL_GREY, xi_l_field_prompt(l->kfield), 0);
	xl_rect(XI_LK_X, 124, XI_LK_COLS * XI_LK_W - 5, 44, 8, 0x0A1224FFu);
	char shown[XI_L_PATH];
	size_t n = strlen(l->ktext);

	if (xi_l_field_secret(l->kfield)) {
		memset(shown, '*', n);
		shown[n] = 0;
	} else
		snprintf(shown, sizeof(shown), "%s", l->ktext);
	int w = xl_text_fit(XI_LK_X + 12, 136, XL_WHITE, shown,
			    XI_LK_COLS * XI_LK_W - 40, 0);
	rect2(XI_LK_X + 14 + w, 134, 2, 24, XL_GOLD, XL_GOLD);
	for (int r = 0; r < XI_LK_ROWS; ++r)
		for (int c = 0; c < XI_LK_COLS; ++c) {
			char k[2] = { xi_lk_layouts[l->klayout][r][c], 0 };

			if (!k[0])
				continue;
			int on = r == l->krow && c == l->kcol,
			    x = XI_LK_X + c * XI_LK_W,
			    y = XI_LK_Y + r * XI_LK_H;
			xl_rect(x, y, XI_LK_W - 5, XI_LK_H - 5, 7,
				on ? XL_ROW : XL_KEY);
			xl_text(x + (XI_LK_W - 5 - xl_text_width(k, 0)) / 2,
				y + 9, on ? XL_GOLD : XL_WHITE, k, 0);
		}
	for (int i = 0; i < XI_LK_SPECIALS; ++i) {
		int x, w2, y = XI_LK_Y + XI_LK_ROWS * XI_LK_H,
			   on = l->krow == XI_LK_ROWS && l->kcol == i;
		xi_l_special_rect(i, &x, &w2);
		int lit = (i == XI_LK_SHIFT && l->klayout == 1) ||
			  (i == XI_LK_SYMBOLS && l->klayout == 2);
		xl_rect(x, y, w2 - 5, XI_LK_H - 5, 7,
			on		? XL_ROW :
			i == XI_LK_DONE ? XL_GREEN :
					  XL_KEY);
		const char *name = i == XI_LK_SYMBOLS && l->klayout == 2 ?
					   "abc" :
					   xi_lk_special_names[i];
		xl_text(x + (w2 - 5 - xl_text_width(name, 0)) / 2, y + 9,
			lit || on ? XL_GOLD : XL_WHITE, name, 0);
	}
	xl_frame_end(
		"A: Type   B: Delete (Cancel)   - / X: Shift   + / Y: Done");
}

/* ---- The card ---- */

static void settings_load(struct XiLSettings *s)
{
	char *text = NULL;
	FILE *f = fopen(XL_SETTINGS, "rb");

	if (f) {
		text = (char *)calloc(1, 8192);
		if (text)
			fread(text, 1, 8191, f);
		fclose(f);
	}
	xi_ls_parse(s, text);
	free(text);
}

static int settings_save(const struct XiLSettings *s)
{
	size_t n = xi_ls_write(s, NULL, 0);
	char *text = (char *)malloc(n + 1);

	if (!text)
		return 0;
	xi_ls_write(s, text, n + 1);
	FILE *f = fopen(XL_SETTINGS ".new", "wb");
	int ok = f && fwrite(text, 1, n, f) == n;

	ok = f && fclose(f) == 0 && ok;
	free(text);
	if (ok) {
		remove(XL_SETTINGS);
		ok = rename(XL_SETTINGS ".new", XL_SETTINGS) == 0;
	}
	xl_logf("[launcher] settings %s %s",
		ok ? "written to" : "NOT written to", XL_SETTINGS);
	return ok;
}

static int exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

static void leave(struct XiLauncher *l)
{
	if (l->dirty)
		settings_save(&l->s);
	l->dirty = 0;
}

int xl_menu(struct XiLauncher *l, int had_file)
{
	char checked[XI_L_PATH] = "";
	int found = 0;

	for (;;) {
		uint32_t pressed = xl_poll();
		int act = xl_stop_asked() ?
				  XI_LA_EXIT :
				  xi_l_step(l, pressed, g_ptr, g_px, g_py);
		if (strcmp(checked, l->s.game)) {
			snprintf(checked, sizeof(checked), "%s", l->s.game);
			found = exists(l->s.game);
		}
		if (act == XI_LA_UPDATE) {
			leave(l);
			xl_update_screen(l);
			continue;
		}
		if (act == XI_LA_EXIT) {
			leave(l);
			return act;
		}
		if (act == XI_LA_PLAY) {
			/* A card that refuses is logged. The game starts. */
			if (l->dirty || !had_file)
				settings_save(&l->s);
			l->dirty = 0;
			return act;
		}
		if (l->screen == XI_LSCR_KEYBOARD)
			draw_keyboard(l);
		else
			draw_menu(l, found);
	}
}

void xl_settings_load(struct XiLSettings *s, int *had)
{
	settings_load(s);
	*had = exists(XL_SETTINGS);
}
