/*
 * The addon host's overlay. It draws, over the game's frame:
 *
 *   - Dear ImGui, the exact build Ashita v4 wraps (1.92.3 WIP docking,
 *     a28cb615)
 *   - text objects (Ashita's font objects, Windower's texts)
 *   - primitives (Ashita's primitives, Windower's images) and textures
 *
 * Drawing goes through the graphics back end (gfx.h), so Metal and D3D12 both
 * get it with no back-end code.
 *
 * There is one ImGui context for every addon. Coordinates are the back buffer's
 * (the game's) pixels.
 *
 * Each frame, addons_frame (the Present hook) runs xi_gui_begin, the addons'
 * drawing events, then xi_gui_end. Then d3d8's overlay hook, just before the
 * frame goes out, draws text objects and primitives in creation order, then
 * ImGui's draw data.
 *
 * Texture ids, both ImTextureID and the ids Lua sees, are small 32-bit numbers.
 * Ashita addons pass a texture as `tonumber(ffi.cast('uint32_t', tex))`, so an
 * id must survive being cut to 32 bits.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

extern "C" {
#include "../../runtime/portable/winapi/d3d8.h"
/* gfx.h, through the render queue on builds that have one (OpenGL). */
#include "../../runtime/portable/gfx/gfx_queue.h"
#include "host.h"
#include "d3d_ffi.h"
#include "../modern.h"
#include "plat.h"
int xi_any_imgui_listener(void);
}

#include <SDL3/SDL.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

/* --- assertions ----------------------------------------------------------- */

extern "C" void xi_imgui_assert(const char *expr, const char *file, int line)
{
	char key[512];
	snprintf(key, sizeof key, "imgui %s:%d", file, line);
	Addon *a = xi_current();
	xi_log_once(key, "ImGui assertion failed%s%s: %s (%s:%d)",
		    a ? " in " : "", a ? a->name : "", expr, file, line);
}

/* --- textures ------------------------------------------------------------- */

struct XiTex {
	uint32_t id;
	GfxTex *gpu;
	int w, h;
	Addon *owner; /* NULL: the host's (ImGui's atlas) */
};

static std::unordered_map<uint32_t, XiTex *> g_tex;
static uint32_t g_next_tex = 0x100;
static GfxTex *g_white;

static XiTex *tex_new(int w, int h, Addon *owner)
{
	XiTex *t = new XiTex();
	t->id = g_next_tex++;
	t->w = w, t->h = h;
	t->owner = owner;
	t->gpu = xi_headless ? NULL :
			       gfx_tex_create(GFX_TEX_2D, 21 /* A8R8G8B8 */,
					      (uint32_t)w, (uint32_t)h, 1,
					      GFX_USE_SAMPLE);
	g_tex[t->id] = t;
	return t;
}

static void tex_free(XiTex *t)
{
	g_tex.erase(t->id);
	if (t->gpu)
		gfx_tex_destroy(t->gpu);
	delete t;
}

static XiTex *tex_of(uint64_t id)
{
	auto it = g_tex.find((uint32_t)id);
	return it == g_tex.end() ? NULL : it->second;
}

/* RGBA bytes to the back end's A8R8G8B8 (B, G, R, A in memory). */
static void upload_rgba(XiTex *t, const uint8_t *rgba, int x, int y, int w,
			int h, int pitch)
{
	if (!t->gpu)
		return;
	std::vector<uint8_t> bgra((size_t)w * h * 4);
	for (int j = 0; j < h; ++j) {
		const uint8_t *s = rgba + (size_t)j * pitch;
		uint8_t *d = &bgra[(size_t)j * w * 4];
		for (int i = 0; i < w; ++i, s += 4, d += 4)
			d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = s[3];
	}
	if (x == 0 && y == 0 && w == t->w && h == t->h)
		gfx_tex_upload(t->gpu, 0, 0, bgra.data(), (uint32_t)w * 4);
	else
		gfx_tex_upload_rect(t->gpu, 0, 0, (uint32_t)x, (uint32_t)y,
				    (uint32_t)w, (uint32_t)h, bgra.data(),
				    (uint32_t)w * 4);
}

/*
 * Load an image file (PNG, BMP, TGA, JPEG...) as a texture. Returns its id, or
 * 0.
 */
extern "C" uint32_t xi_gui_texture_file(const char *path, int *w, int *h)
{
	char host[1200];
	xi_host_path(path, host, sizeof host);
	int iw, ih, n;
	uint8_t *px = stbi_load(host, &iw, &ih, &n, 4);
	if (!px)
		return 0;
	XiTex *t = tex_new(iw, ih, xi_current());
	upload_rgba(t, px, 0, 0, iw, ih, iw * 4);
	stbi_image_free(px);
	if (w)
		*w = iw;
	if (h)
		*h = ih;
	return t->id;
}

/*
 * Load an image in memory (a file's bytes). When w and h are given, the bytes
 * are raw RGBA pixels (BGRA when bgra is set).
 */
extern "C" uint32_t xi_gui_texture_memory(const uint8_t *data, size_t n, int w,
					  int h, int bgra, int *ow, int *oh)
{
	if (w > 0 && h > 0) {
		if (n < (size_t)w * h * 4)
			return 0;
		std::vector<uint8_t> rgba(data, data + (size_t)w * h * 4);
		if (bgra)
			for (size_t i = 0; i < rgba.size(); i += 4)
				std::swap(rgba[i], rgba[i + 2]);
		XiTex *t = tex_new(w, h, xi_current());
		upload_rgba(t, rgba.data(), 0, 0, w, h, w * 4);
		if (ow)
			*ow = w;
		if (oh)
			*oh = h;
		return t->id;
	}
	int iw, ih, c;
	uint8_t *px = stbi_load_from_memory(data, (int)n, &iw, &ih, &c, 4);
	if (!px)
		return 0;
	XiTex *t = tex_new(iw, ih, xi_current());
	upload_rgba(t, px, 0, 0, iw, ih, iw * 4);
	stbi_image_free(px);
	if (ow)
		*ow = iw;
	if (oh)
		*oh = ih;
	return t->id;
}

extern "C" void xi_gui_texture_free(uint32_t id)
{
	XiTex *t = tex_of(id);
	if (t && t->owner)
		tex_free(t);
}

extern "C" int xi_gui_texture_size(uint32_t id, int *w, int *h)
{
	XiTex *t = tex_of(id);
	if (!t)
		return 0;
	*w = t->w, *h = t->h;
	return 1;
}

/* --- text objects and primitives ------------------------------------------ */

/*
 * Split text into runs of one colour: Windower's \cs(r,g,b) ... \cr and
 * Ashita's |cAARRGGBB| ... |r. Offsets index XiText::text.
 */
struct TextRun {
	uint32_t off, len;
	uint32_t color; /* ARGB */
};

/* Pre-split line segment with cached offset relative to (x + pad, y + pad). */
struct TextSeg {
	uint32_t off, len;
	ImU32 col;
	float dx, dy;
};

struct XiText {
	uint32_t id;
	Addon *owner;
	std::string text;
	std::string family = "Arial";
	float size = 12.0f; /* pixels */
	int bold = 0, italic = 0, visible = 1;
	float x = 0, y = 0;
	uint32_t color = 0xFFFFFFFF; /* ARGB */
	uint32_t stroke_color = 0xFF000000; /* ARGB */
	float stroke = 0; /* outline width, pixels */
	int bg_visible = 0;
	uint32_t bg_color = 0x80000000;
	float pad = 0;
	int right = 0, bottom = 0; /* x is the right edge / y the bottom edge */
	float w_fixed = 0, h_fixed = 0; /* > 0: the box is this size */
	uint32_t parent = 0;
	int anchor = 0; /* Ashita's FrameAnchor: 0 TL, 1 TR, 2 BL, 3 BR */
	int locked = 0, can_focus = 1;
	int em = 0; /* size is the em (Windows fonts), not ImGui's line */
	float ext_w = 0, ext_h = 0; /* as drawn last */
	uint32_t order;
	/* Cached font, parsed runs, and measured bounds. */
	ImFont *cached_font = NULL;
	float cached_px = 0, cached_scale = 0;
	float cached_w = 0, cached_h = 0;
	int font_dirty = 1, runs_dirty = 1, metrics_dirty = 1, segs_dirty = 1;
	std::vector<TextRun> cached_runs;
	std::vector<TextSeg> cached_segs;
};

struct XiPrim {
	uint32_t id;
	Addon *owner;
	float x = 0, y = 0, w = 0, h = 0;
	uint32_t color = 0xFFFFFFFF; /* ARGB */
	uint32_t tex = 0;
	int visible = 1;
	int fit = 1, repeat = 0;
	float tex_x = 0, tex_y = 0, scale_x = 1, scale_y = 1;
	int locked = 0, can_focus = 1;
	uint32_t order;
};

static std::vector<XiText *> g_texts;
static std::vector<XiPrim *> g_prims;
static uint32_t g_next_obj = 1, g_order;

extern "C" uint32_t xi_text_new(void)
{
	XiText *t = new XiText();
	t->id = g_next_obj++;
	t->owner = xi_current();
	t->order = g_order++;
	g_texts.push_back(t);
	return t->id;
}

static XiText *text_of(uint32_t id)
{
	for (XiText *t : g_texts)
		if (t->id == id)
			return t;
	return NULL;
}

extern "C" void xi_text_delete(uint32_t id)
{
	for (size_t i = 0; i < g_texts.size(); ++i)
		if (g_texts[i]->id == id) {
			delete g_texts[i];
			g_texts.erase(g_texts.begin() + (long)i);
			return;
		}
}

extern "C" uint32_t xi_prim_new(void)
{
	XiPrim *p = new XiPrim();
	p->id = g_next_obj++;
	p->owner = xi_current();
	p->order = g_order++;
	g_prims.push_back(p);
	return p->id;
}

static XiPrim *prim_of(uint32_t id)
{
	for (XiPrim *p : g_prims)
		if (p->id == id)
			return p;
	return NULL;
}

extern "C" void xi_prim_delete(uint32_t id)
{
	for (size_t i = 0; i < g_prims.size(); ++i)
		if (g_prims[i]->id == id) {
			delete g_prims[i];
			g_prims.erase(g_prims.begin() + (long)i);
			return;
		}
}

/*
 * Fields by name, as numbers or strings. The Lua layers read and write objects
 * through these.
 */
extern "C" int xi_text_set(uint32_t id, const char *f, double n, const char *s)
{
	XiText *t = text_of(id);
	if (!t)
		return 0;
#define NUM(name, field) \
	else if (!strcmp(f, name)) t->field = (decltype(t->field))n
	if (!strcmp(f, "text")) {
		const char *ns = s ? s : "";
		if (t->text != ns) {
			t->text = ns;
			t->runs_dirty = 1;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "font")) {
		const char *ns = s ? s : "Arial";
		if (t->family != ns) {
			t->family = ns;
			t->font_dirty = 1;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "size")) {
		float v = (float)n;
		if (t->size != v) {
			t->size = v;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "bold")) {
		int v = (int)n;
		if (t->bold != v) {
			t->bold = v;
			t->font_dirty = 1;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "italic")) {
		int v = (int)n;
		if (t->italic != v) {
			t->italic = v;
			t->font_dirty = 1;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "color")) {
		uint32_t v = (uint32_t)n;
		if (t->color != v) {
			t->color = v;
			t->runs_dirty = 1;
			t->segs_dirty = 1;
		}
	} else if (!strcmp(f, "em")) {
		int v = (int)n;
		if (t->em != v) {
			t->em = v;
			t->metrics_dirty = 1;
			t->segs_dirty = 1;
		}
	}
	NUM("visible", visible);
	NUM("x", x);
	NUM("y", y);
	NUM("stroke_color", stroke_color);
	NUM("stroke", stroke);
	NUM("bg_visible", bg_visible);
	NUM("bg_color", bg_color);
	NUM("pad", pad);
	NUM("right", right);
	NUM("bottom", bottom);
	NUM("width", w_fixed);
	NUM("height", h_fixed);
	NUM("parent", parent);
	NUM("anchor", anchor);
	NUM("locked", locked);
	NUM("can_focus", can_focus);
	else return 0;
#undef NUM
	return 1;
}

static void text_extents(XiText *t, float *w, float *h);

extern "C" int xi_text_get(uint32_t id, const char *f, double *n,
			   const char **s)
{
	XiText *t = text_of(id);
	if (!t)
		return 0;
	*s = NULL;
#define NUM(name, field) else if (!strcmp(f, name)) *n = (double)t->field
	if (!strcmp(f, "text"))
		*s = t->text.c_str();
	else if (!strcmp(f, "font"))
		*s = t->family.c_str();
	else if (!strcmp(f, "extent_w") || !strcmp(f, "extent_h")) {
		float w, h;
		text_extents(t, &w, &h);
		*n = f[7] == 'w' ? w : h;
	}
	NUM("size", size);
	NUM("bold", bold);
	NUM("italic", italic);
	NUM("visible", visible);
	NUM("x", x);
	NUM("y", y);
	NUM("color", color);
	NUM("stroke_color", stroke_color);
	NUM("stroke", stroke);
	NUM("bg_visible", bg_visible);
	NUM("bg_color", bg_color);
	NUM("pad", pad);
	NUM("right", right);
	NUM("bottom", bottom);
	NUM("width", w_fixed);
	NUM("height", h_fixed);
	NUM("parent", parent);
	NUM("anchor", anchor);
	NUM("locked", locked);
	NUM("can_focus", can_focus);
	else return 0;
#undef NUM
	return 1;
}

extern "C" int xi_prim_set(uint32_t id, const char *f, double n)
{
	XiPrim *p = prim_of(id);
	if (!p)
		return 0;
#define NUM(name, field) \
	else if (!strcmp(f, name)) p->field = (decltype(p->field))n
	if (0)
		;
	NUM("x", x);
	NUM("y", y);
	NUM("width", w);
	NUM("height", h);
	NUM("color", color);
	NUM("texture", tex);
	NUM("visible", visible);
	NUM("fit", fit);
	NUM("repeat", repeat);
	NUM("tex_x", tex_x);
	NUM("tex_y", tex_y);
	NUM("scale_x", scale_x);
	NUM("scale_y", scale_y);
	NUM("locked", locked);
	NUM("can_focus", can_focus);
	else return 0;
#undef NUM
	return 1;
}

extern "C" int xi_prim_get(uint32_t id, const char *f, double *n)
{
	XiPrim *p = prim_of(id);
	if (!p)
		return 0;
#define NUM(name, field) else if (!strcmp(f, name)) *n = (double)p->field
	if (0)
		;
	NUM("x", x);
	NUM("y", y);
	NUM("width", w);
	NUM("height", h);
	NUM("color", color);
	NUM("texture", tex);
	NUM("visible", visible);
	NUM("fit", fit);
	NUM("repeat", repeat);
	NUM("tex_x", tex_x);
	NUM("tex_y", tex_y);
	NUM("scale_x", scale_x);
	NUM("scale_y", scale_y);
	NUM("locked", locked);
	NUM("can_focus", can_focus);
	else return 0;
#undef NUM
	return 1;
}

/* --- fonts ---------------------------------------------------------------- */

/*
 * Find the font file for a family and style. Looks in <data dir>/fonts/, then
 * the system's font folders, then fontconfig on Linux (fontconfig_file).
 */
static std::unordered_map<std::string, ImFont *> g_fonts;
static ImFont *g_default_font;
/*
 * ImGui sizes a font from ascent to descent (hhea). Windows' CreateFont with a
 * negative height sizes the em, and that is what Windower's and Ashita's point
 * sizes become. This is the ratio of the first to the second (1.12 for Arial).
 * A text with em set is drawn at its size times this.
 */
static std::unordered_map<ImFont *, float> g_font_em;

static float em_factor(const std::string &path)
{
	FILE *fp = fopen(path.c_str(), "rb");
	if (!fp)
		return 1.0f;
	unsigned char b[4096];
	size_t n = fread(b, 1, sizeof b, fp);
	auto u16 = [&](size_t o) {
		return o + 2 <= n ? (unsigned)(b[o] << 8 | b[o + 1]) : 0u;
	};
	auto u32 = [&](size_t o) {
		return o + 4 <= n ? (uint32_t)u16(o) << 16 | u16(o + 2) : 0u;
	};
	size_t base = 0;
	if (n >= 16 && !memcmp(b, "ttcf", 4))
		base = u32(12); /* a collection: its first font */
	unsigned em = 0;
	int asc = 0, desc = 0;
	for (unsigned i = 0, tables = u16(base + 4); i < tables; ++i) {
		size_t rec = base + 12 + i * 16;
		if (rec + 16 > n)
			break;
		uint32_t off = u32(rec + 8);
		unsigned char tag[4];
		memcpy(tag, b + rec, 4);
		unsigned char t[54] = { 0 };
		if (!memcmp(tag, "head", 4) || !memcmp(tag, "hhea", 4)) {
			fseek(fp, (long)off, SEEK_SET);
			if (fread(t, 1, sizeof t, fp) < 8)
				continue;
			if (tag[1] == 'e')
				em = (unsigned)(t[18] << 8 | t[19]);
			else
				asc = (int16_t)(t[4] << 8 | t[5]),
				desc = (int16_t)(t[6] << 8 | t[7]);
		}
	}
	fclose(fp);
	if (!em || asc - desc <= 0)
		return 1.0f;
	return (float)(asc - desc) / (float)em;
}

/* The ImGui size a text is drawn at. */
static float text_px(ImFont *f, float size, int em)
{
	if (!em)
		return size;
	auto it = g_font_em.find(f);
	return it != g_font_em.end() ? size * it->second : size;
}

static int file_exists(const char *p)
{
	PlatStat st;
	return plat_stat(p, &st);
}

/*
 * Windows' own font files and the families they hold. Addons open these from
 * C:\Windows\Fonts\ and ask for these families by name, expecting them to exist
 * (xi_gui_windows_font, fontconfig_file).
 */
static const struct WindowsFont {
	const char *file;
	const char *family;
	int bold, italic;
} WINDOWS_FONTS[] = {
	{ "arial.ttf", "Arial", 0, 0 },
	{ "arialbd.ttf", "Arial", 1, 0 },
	{ "ariali.ttf", "Arial", 0, 1 },
	{ "arialbi.ttf", "Arial", 1, 1 },
	{ "calibri.ttf", "Calibri", 0, 0 },
	{ "calibrib.ttf", "Calibri", 1, 0 },
	{ "consola.ttf", "Consolas", 0, 0 },
	{ "consolab.ttf", "Consolas", 1, 0 },
	{ "consolai.ttf", "Consolas", 0, 1 },
	{ "consolaz.ttf", "Consolas", 1, 1 },
	{ "cour.ttf", "Courier New", 0, 0 },
	{ "courbd.ttf", "Courier New", 1, 0 },
	{ "georgia.ttf", "Georgia", 0, 0 },
	{ "georgiab.ttf", "Georgia", 1, 0 },
	{ "lucon.ttf", "Lucida Console", 0, 0 },
	{ "micross.ttf", "Microsoft Sans Serif", 0, 0 },
	{ "segoeui.ttf", "Segoe UI", 0, 0 },
	{ "segoeuib.ttf", "Segoe UI", 1, 0 },
	{ "tahoma.ttf", "Tahoma", 0, 0 },
	{ "tahomabd.ttf", "Tahoma", 1, 0 },
	{ "times.ttf", "Times New Roman", 0, 0 },
	{ "timesbd.ttf", "Times New Roman", 1, 0 },
	{ "trebuc.ttf", "Trebuchet MS", 0, 0 },
	{ "trebucbd.ttf", "Trebuchet MS", 1, 0 },
	{ "verdana.ttf", "Verdana", 0, 0 },
	{ "verdanab.ttf", "Verdana", 1, 0 },
	{ "msgothic.ttc", "MS Gothic", 0, 0 },
	{ "meiryo.ttc", "Meiryo", 0, 0 },
	{ "impact.ttf", "Impact", 0, 0 },
	{ "comic.ttf", "Comic Sans MS", 0, 0 },
};

#if !defined(__APPLE__) && !defined(_WIN32)
#include <dlfcn.h>
#include <strings.h>

/*
 * Linux: fontconfig, the system's own resolver. It covers every font folder and
 * has stand-ins (Arial is Liberation Sans). It is dlopen'd, so a system without
 * it (Android) still runs.
 *
 * Its nearest face counts only for a Windows family (WINDOWS_FONTS, or
 * Helvetica, gdifont's last resort). Any other family must match exactly, so
 * GetFontAvailable stays honest.
 */
static std::string fontconfig_file(const std::string &family, int bold,
				   int italic)
{
	typedef struct FcPattern FcPattern;
	static void *lib = dlopen("libfontconfig.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!lib)
		return std::string();
	static auto parse = (FcPattern * (*)(const unsigned char *))
		dlsym(lib, "FcNameParse");
	static auto substitute = (int (*)(void *, FcPattern *,
					  int))dlsym(lib, "FcConfigSubstitute");
	static auto defaults =
		(void (*)(FcPattern *))dlsym(lib, "FcDefaultSubstitute");
	static auto match = (FcPattern * (*)(void *, FcPattern *, int *))
		dlsym(lib, "FcFontMatch");
	static auto get =
		(int (*)(const FcPattern *, const char *, int,
			 unsigned char **))dlsym(lib, "FcPatternGetString");
	static auto destroy =
		(void (*)(FcPattern *))dlsym(lib, "FcPatternDestroy");
	if (!parse || !substitute || !defaults || !match || !get || !destroy)
		return std::string();
	/* The name in fontconfig's syntax: - : , \ escaped, then the style. */
	std::string name;
	for (char c : family) {
		if (strchr("-:,\\", c))
			name += '\\';
		name += c;
	}
	name += bold ? ":bold" : "", name += italic ? ":italic" : "";
	FcPattern *pat = parse((const unsigned char *)name.c_str());
	if (!pat)
		return std::string();
	substitute(NULL, pat, 0 /* FcMatchPattern */);
	defaults(pat);
	int result = 0;
	FcPattern *found = match(NULL, pat, &result);
	destroy(pat);
	if (!found)
		return std::string();
	std::string path;
	unsigned char *file = NULL;
	if (get(found, "file", 0, &file) == 0 /* FcResultMatch */ && file) {
		int ok = !strcasecmp(family.c_str(), "helvetica");
		for (auto &w : WINDOWS_FONTS)
			ok |= !strcasecmp(family.c_str(), w.family);
		unsigned char *fam = NULL;
		for (int i = 0;
		     !ok && get(found, "family", i, &fam) == 0 && fam; ++i)
			ok = !strcasecmp((const char *)fam, family.c_str());
		if (ok)
			path = (const char *)file;
	}
	destroy(found);
	return path;
}
#endif

static std::string font_file(const std::string &family, int bold, int italic)
{
	static const char *const DIRS[] = {
#if defined(__APPLE__)
		"/System/Library/Fonts/Supplemental/",
		"/System/Library/Fonts/",
		"/Library/Fonts/",
#elif defined(_WIN32)
		"C:\\Windows\\Fonts\\",
#else
		"/usr/share/fonts/truetype/",
		"/usr/share/fonts/",
#endif
	};
	/*
	 * Windows families the addons ask for, and their stand-ins elsewhere.
	 */
	static const struct {
		const char *family;
		const char *alt;
	} ALT[] = {
		{ "consolas", "Menlo" },	  { "segoe ui", "Helvetica" },
		{ "tahoma", "Verdana" },	  { "ms gothic", "Osaka" },
		{ "meiryo", "Hiragino Sans GB" }, { "lucida console", "Menlo" },
		{ "calibri", "Helvetica" }
	};
	std::vector<std::string> names;
	std::string style = bold && italic ? " Bold Italic" :
			    bold	   ? " Bold" :
			    italic	   ? " Italic" :
					     "";
	names.push_back(family + style);
	names.push_back(family);
	std::string low = family;
	for (char &c : low)
		c = (char)tolower((unsigned char)c);
	for (auto &a : ALT)
		if (low == a.family)
			names.push_back(std::string(a.alt) + style),
				names.push_back(a.alt);
	std::string data = std::string(xi_data_dir()) + "fonts/";
	for (const std::string &n : names) {
		for (const char *ext : { ".ttf", ".otf", ".ttc", ".TTF" }) {
			std::string p = data + n + ext;
			if (file_exists(p.c_str()))
				return p;
			for (const char *d : DIRS) {
				p = std::string(d) + n + ext;
				if (file_exists(p.c_str()))
					return p;
			}
		}
	}
#if !defined(__APPLE__) && !defined(_WIN32)
	/*
	 * Fonts in folders of their own, found by family rather than file name.
	 * The folders above hold few of them.
	 */
	if (!family.empty())
		return fontconfig_file(family, bold, italic);
#endif
	return std::string();
}

/*
 * Find a Windows font file by name, such as consola.ttf or tahomabd.ttf, which
 * addons open from C:\Windows\Fonts\. Uses the real file if the player put it
 * in <data dir>/fonts/. Else the family's own file on this system. Else a
 * stand-in from font_file (Consolas -> Menlo, Segoe UI -> Helvetica, ...).
 */
extern "C" int xi_gui_windows_font(const char *file, char *out, size_t n)
{
	std::string low = file;
	for (char &c : low)
		c = (char)tolower((unsigned char)c);
	/* The real file, if the player has it. */
	std::string mine = std::string(xi_data_dir()) + "fonts/" + low;
	if (file_exists(mine.c_str()))
		return snprintf(out, n, "%s", mine.c_str()), 1;
	std::string family = low.substr(0, low.find_last_of('.'));
	int bold = 0, italic = 0;
	for (auto &f : WINDOWS_FONTS)
		if (low == f.file)
			family = f.family, bold = f.bold, italic = f.italic;
	std::string path = font_file(family, bold, italic);
	if (path.empty())
		path = font_file("Arial", bold, italic);
	if (path.empty())
		return 0;
	char key[200];
	snprintf(key, sizeof key, "winfont %s", low.c_str());
	xi_log_once(key, "Windows font %s: %s", file, path.c_str());
	snprintf(out, n, "%s", path.c_str());
	return 1;
}

static ImFont *font_for(const std::string &family, int bold, int italic)
{
	std::string key = family + (bold ? "|b" : "|") + (italic ? "i" : "");
	auto it = g_fonts.find(key);
	if (it != g_fonts.end())
		return it->second;
	ImFont *f = NULL;
	std::string path = font_file(family, bold, italic);
	/*
	 * Windows' font mapper gives Arial for a family it does not have (such
	 * as xivbar's "sans-serif"). Use Arial's metrics: the default font
	 * standing in is smaller and sits higher.
	 */
	if (path.empty() && !family.empty())
		path = font_file("Arial", bold, italic);
	if (!path.empty()) {
		ImFontConfig cfg;
		cfg.OversampleH = 2;
		f = ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(),
							     16.0f, &cfg);
		if (f)
			g_font_em[f] = em_factor(path);
	}
	if (!f) {
		xi_log_once(
			key.c_str(),
			"font %s%s%s: not found, the default font stands in",
			family.c_str(), bold ? " bold" : "",
			italic ? " italic" : "");
		f = g_default_font;
	}
	g_fonts[key] = f;
	return f;
}

/* --- colour codes in text ------------------------------------------------- */

static void runs_of(const std::string &text, uint32_t base,
		    std::vector<TextRun> &out)
{
	out.clear();
	const char *begin = text.c_str();
	const char *end = begin + text.size();
	const char *p = begin;
	const char *start = begin;
	uint32_t cur = base;
	while (p < end) {
		if (p[0] == '\\' && p + 3 < end && p[1] == 'c' && p[2] == 's' &&
		    p[3] == '(') {
			int r, g, b, n = 0;
			if (sscanf(p + 4, "%d ,%d ,%d )%n", &r, &g, &b, &n) ==
				    3 &&
			    n) {
				if (p > start)
					out.push_back(
						{ (uint32_t)(start - begin),
						  (uint32_t)(p - start), cur });
				cur = (base & 0xFF000000u) |
				      (uint32_t)(r & 255) << 16 |
				      (uint32_t)(g & 255) << 8 |
				      (uint32_t)(b & 255);
				p += 4 + n;
				start = p;
				continue;
			}
		}
		if (p[0] == '\\' && p + 2 < end && p[1] == 'c' && p[2] == 'r') {
			if (p > start)
				out.push_back({ (uint32_t)(start - begin),
						(uint32_t)(p - start), cur });
			cur = base;
			p += 3;
			start = p;
			continue;
		}
		if (p[0] == '|' && (size_t)(end - p) >= 11 && p[1] == 'c' &&
		    p[10] == '|') {
			if (p > start)
				out.push_back({ (uint32_t)(start - begin),
						(uint32_t)(p - start), cur });
			char hex[9];
			memcpy(hex, p + 2, 8);
			hex[8] = 0;
			cur = (uint32_t)strtoul(hex, NULL, 16);
			p += 11;
			start = p;
			continue;
		}
		if (p[0] == '|' && p + 1 < end && p[1] == 'r') {
			if (p > start)
				out.push_back({ (uint32_t)(start - begin),
						(uint32_t)(p - start), cur });
			cur = base;
			p += 2;
			start = p;
			continue;
		}
		++p;
	}
	if (p > start)
		out.push_back({ (uint32_t)(start - begin),
				(uint32_t)(p - start), cur });
}

static ImU32 im_color(uint32_t argb)
{
	return IM_COL32((argb >> 16) & 255, (argb >> 8) & 255, argb & 255,
			argb >> 24);
}

static int text_update_cache(XiText *t, int need_segs)
{
	if (!ImGui::GetCurrentContext())
		return 0;
	float scale = ImGui::GetIO().DisplayFramebufferScale.x;
	if (t->font_dirty || !t->cached_font) {
		t->cached_font = font_for(t->family, t->bold, t->italic);
		t->font_dirty = 0;
		t->metrics_dirty = 1;
		t->segs_dirty = 1;
	}
	if (t->cached_scale != scale) {
		t->cached_scale = scale;
		t->metrics_dirty = 1;
		t->segs_dirty = 1;
	}
	if (t->runs_dirty) {
		runs_of(t->text, t->color, t->cached_runs);
		t->runs_dirty = 0;
		t->segs_dirty = 1;
	}
	if (t->metrics_dirty) {
		ImFont *f = t->cached_font;
		t->cached_px = text_px(f, t->size, t->em);
		static std::string plain;
		plain.clear();
		const char *base = t->text.c_str();
		for (const TextRun &r : t->cached_runs)
			plain.append(base + r.off, r.len);
		ImVec2 sz = f->CalcTextSizeA(t->cached_px, FLT_MAX, 0.0f,
					     plain.c_str(),
					     plain.c_str() + plain.size());
		t->cached_w = sz.x;
		t->cached_h = sz.y;
		t->metrics_dirty = 0;
		t->segs_dirty = 1;
	}
	if (need_segs && t->segs_dirty) {
		t->cached_segs.clear();
		ImFont *f = t->cached_font;
		float px = t->cached_px;
		float line_h = f->CalcTextSizeA(px, FLT_MAX, 0, "A").y;
		float dx = 0.0f, dy = 0.0f;
		const char *base = t->text.c_str();
		for (const TextRun &r : t->cached_runs) {
			const char *s = base + r.off;
			const char *re = s + r.len;
			ImU32 col = im_color(r.color);
			while (s < re) {
				const char *nl = (const char *)memchr(
					s, '\n', (size_t)(re - s));
				const char *e = nl ? nl : re;
				if (e > s) {
					t->cached_segs.push_back(
						{ (uint32_t)(s - base),
						  (uint32_t)(e - s), col, dx,
						  dy });
					dx += f->CalcTextSizeA(px, FLT_MAX, 0,
							       s, e)
						      .x;
				}
				if (nl) {
					dx = 0.0f;
					dy += line_h;
					s = nl + 1;
				} else {
					s = e;
				}
			}
		}
		t->segs_dirty = 0;
	}
	return 1;
}

static void text_extents(XiText *t, float *w, float *h)
{
	if (!text_update_cache(t, 0)) {
		*w = *h = 0;
		return;
	}
	*w = t->w_fixed > 0 ? t->w_fixed : t->cached_w + t->pad * 2;
	*h = t->h_fixed > 0 ? t->h_fixed : t->cached_h + t->pad * 2;
}

/* The top left of a text object's box, following its parent and anchor. */
static void text_origin(XiText *t, float w, float h, float *ox, float *oy,
			int depth)
{
	float x = t->x, y = t->y;
	if (t->parent && depth < 8) {
		XiText *p = text_of(t->parent);
		if (p) {
			float pw, ph, px, py;
			text_extents(p, &pw, &ph);
			text_origin(p, pw, ph, &px, &py, depth + 1);
			x += (t->anchor & 1) ? px + pw : px;
			y += (t->anchor & 2) ? py + ph : py;
		}
	}
	if (t->right)
		x -= w;
	if (t->bottom)
		y -= h;
	*ox = x, *oy = y;
}

static void draw_text(ImDrawList *dl, XiText *t)
{
	if (!text_update_cache(t, 1))
		return;
	ImFont *f = t->cached_font;
	float w = t->w_fixed > 0 ? t->w_fixed : t->cached_w + t->pad * 2;
	float h = t->h_fixed > 0 ? t->h_fixed : t->cached_h + t->pad * 2;
	float x, y;
	text_origin(t, w, h, &x, &y, 0);
	t->ext_w = w, t->ext_h = h;
	if (t->bg_visible)
		dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h),
				  im_color(t->bg_color));
	const float px = t->cached_px;
	const float ox = x + t->pad, oy = y + t->pad;
	const char *base = t->text.c_str();
	const int fake_bold = t->bold && f == g_default_font;
	const ImU32 sc = t->stroke > 0 ? im_color(t->stroke_color) : 0;
	for (const TextSeg &seg : t->cached_segs) {
		const char *s = base + seg.off;
		const char *e = s + seg.len;
		float cx = ox + seg.dx, cy = oy + seg.dy;
		if (t->stroke > 0) {
			float k = t->stroke;
			for (int dy = -1; dy <= 1; ++dy)
				for (int dx = -1; dx <= 1; ++dx)
					if (dx || dy)
						dl->AddText(f, px,
							    ImVec2(cx + dx * k,
								   cy + dy * k),
							    sc, s, e);
		}
		dl->AddText(f, px, ImVec2(cx, cy), seg.col, s, e);
		if (fake_bold)
			dl->AddText(f, px, ImVec2(cx + 1, cy), seg.col, s, e);
	}
}

static void draw_prim(ImDrawList *dl, XiPrim *p)
{
	ImVec2 a(p->x, p->y),
		b(p->x + p->w * p->scale_x, p->y + p->h * p->scale_y);
	ImU32 c = im_color(p->color);
	XiTex *t = p->tex ? tex_of(p->tex) : NULL;
	if (!t) {
		dl->AddRectFilled(a, b, c);
		return;
	}
	ImVec2 uv0(p->tex_x / t->w, p->tex_y / t->h), uv1(1, 1);
	if (p->repeat)
		uv1 = ImVec2(uv0.x + (b.x - a.x) / t->w,
			     uv0.y + (b.y - a.y) / t->h);
	else if (!p->fit)
		uv1 = ImVec2(uv0.x + p->w / t->w, uv0.y + p->h / t->h);
	dl->AddImage(ImTextureRef((ImTextureID)t->id), a, b, uv0, uv1, c);
}

/* --- ImGui's textures (1.92: the renderer creates and updates them) ------- */

static void update_texture(ImTextureData *td)
{
	if (td->Status == ImTextureStatus_WantCreate) {
		XiTex *t = tex_new(td->Width, td->Height, NULL);
		const uint8_t *px = (const uint8_t *)td->GetPixels();
		if (td->Format == ImTextureFormat_RGBA32)
			upload_rgba(t, px, 0, 0, td->Width, td->Height,
				    td->GetPitch());
		else {
			std::vector<uint8_t> rgba((size_t)td->Width *
						  td->Height * 4);
			for (int j = 0; j < td->Height; ++j)
				for (int i = 0; i < td->Width; ++i) {
					uint8_t a =
						px[(size_t)j * td->GetPitch() +
						   i];
					uint8_t *d =
						&rgba[((size_t)j * td->Width +
						       i) *
						      4];
					d[0] = d[1] = d[2] = 255, d[3] = a;
				}
			upload_rgba(t, rgba.data(), 0, 0, td->Width, td->Height,
				    td->Width * 4);
		}
		td->SetTexID((ImTextureID)t->id);
		td->SetStatus(ImTextureStatus_OK);
	} else if (td->Status == ImTextureStatus_WantUpdates) {
		XiTex *t = tex_of((uint64_t)td->GetTexID());
		if (t) {
			ImTextureRect r = td->UpdateRect;
			const uint8_t *base =
				(const uint8_t *)td->GetPixelsAt(r.x, r.y);
			if (td->Format == ImTextureFormat_RGBA32)
				upload_rgba(t, base, r.x, r.y, r.w, r.h,
					    td->GetPitch());
			else {
				std::vector<uint8_t> rgba((size_t)r.w * r.h *
							  4);
				for (int j = 0; j < r.h; ++j)
					for (int i = 0; i < r.w; ++i) {
						uint8_t a = base
							[(size_t)j *
								 td->GetPitch() +
							 i];
						uint8_t *d =
							&rgba[((size_t)j * r.w +
							       i) *
							      4];
						d[0] = d[1] = d[2] = 255,
						d[3] = a;
					}
				upload_rgba(t, rgba.data(), r.x, r.y, r.w, r.h,
					    r.w * 4);
			}
		}
		td->SetStatus(ImTextureStatus_OK);
	} else if (td->Status == ImTextureStatus_WantDestroy &&
		   td->UnusedFrames > 0) {
		XiTex *t = tex_of((uint64_t)td->GetTexID());
		if (t)
			tex_free(t);
		td->SetTexID(ImTextureID_Invalid);
		td->SetStatus(ImTextureStatus_Destroyed);
	}
}

/* --- drawing through gfx.h ------------------------------------------------ */

struct Vtx {
	float x, y, z, rhw;
	uint32_t color; /* D3DCOLOR: ARGB */
	float u, v;
};

static GfxDraw g_gd;
static std::vector<Vtx> g_vtx;

static void draw_setup(uint32_t w, uint32_t h)
{
	GfxDraw *d = &g_gd;
	memset(d, 0, sizeof *d);
	d->vs.rhw = 1;
	d->vs.el[GFX_R_POSITION] = GfxElem{ 1, 0, GFX_FLOAT4, 0 };
	d->vs.el[GFX_R_DIFFUSE] = GfxElem{ 1, 0, GFX_D3DCOLOR, 0 };
	d->vs.el[GFX_R_TEXCOORD0] = GfxElem{ 1, 0, GFX_FLOAT2, 0 };
	d->u.offset[GFX_R_POSITION] = 0;
	d->u.offset[GFX_R_DIFFUSE] = 16;
	d->u.offset[GFX_R_TEXCOORD0] = 20;
	d->u.stride[0] = sizeof(Vtx);
	d->vs.ntex = 1;
	d->fs.nstages = 1;
	GfxStage *st = &d->fs.st[0];
	st->cop = 4, st->ca1 = 2, st->ca2 = 0,
	st->ca0 = 1; /* MODULATE texture, diffuse */
	st->aop = 4, st->aa1 = 2, st->aa2 = 0, st->aa0 = 1;
	st->result = 1;
	st->tex = 1;
	st->ncoord = 2;
	d->samp[0] = GfxSampler{
		3, 3, 3, 2, 2, 0, 1, 0, 0, { 0 }, 0
	}; /* clamp, linear */
	d->pipe.blend = 1, d->pipe.src = 5, d->pipe.dst = 6,
	d->pipe.op = 1; /* SRCALPHA, INVSRCALPHA */
	d->pipe.write_mask = 0xF;
	d->cull = 1, d->fill = 3;
	d->u.vp[0] = 0, d->u.vp[1] = 0, d->u.vp[2] = (float)w,
	d->u.vp[3] = (float)h;
	float zmin = 0, zmax = 1;
	d->vp[0] = 0, d->vp[1] = 0, d->vp[2] = w, d->vp[3] = h;
	memcpy(&d->vp[4], &zmin, 4);
	memcpy(&d->vp[5], &zmax, 4);
	d->prim = GFX_TRIANGLELIST;
	d->index_size = 2;
}

static void render_draw_data(ImDrawData *dd, uint32_t w, uint32_t h)
{
	if (!dd || !dd->CmdListsCount)
		return;
	GfxDraw *d = &g_gd;
	ImVec2 off = dd->DisplayPos, scale = dd->FramebufferScale;
	for (int n = 0; n < dd->CmdListsCount; ++n) {
		const ImDrawList *cl = dd->CmdLists[n];
		if (!cl->VtxBuffer.Size || !cl->CmdBuffer.Size)
			continue;
		g_vtx.resize((size_t)cl->VtxBuffer.Size);
		for (int i = 0; i < cl->VtxBuffer.Size; ++i) {
			const ImDrawVert &v = cl->VtxBuffer[i];
			uint32_t c = v.col; /* ABGR */
			g_vtx[(size_t)i] =
				Vtx{ (v.pos.x - off.x) * scale.x,
				     (v.pos.y - off.y) * scale.y,
				     0.0f,
				     1.0f,
				     (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) |
					     ((c >> 16) & 0xFFu),
				     v.uv.x,
				     v.uv.y };
		}
		for (int c = 0; c < cl->CmdBuffer.Size; ++c) {
			const ImDrawCmd &cmd = cl->CmdBuffer[c];
			if (cmd.UserCallback) {
				if (cmd.UserCallback !=
				    ImDrawCallback_ResetRenderState)
					cmd.UserCallback(cl, &cmd);
				continue;
			}
			float x0 = (cmd.ClipRect.x - off.x) * scale.x,
			      y0 = (cmd.ClipRect.y - off.y) * scale.y;
			float x1 = (cmd.ClipRect.z - off.x) * scale.x,
			      y1 = (cmd.ClipRect.w - off.y) * scale.y;
			if (x1 <= x0 || y1 <= y0 || !cmd.ElemCount)
				continue;
			XiTex *t = tex_of((uint64_t)cmd.GetTexID());
			d->tex[0] = t && t->gpu ? t->gpu : g_white;
			d->scissor[0] = (int32_t)floorf(x0 < 0 ? 0 : x0),
			d->scissor[1] = (int32_t)floorf(y0 < 0 ? 0 : y0);
			d->scissor[2] = (int32_t)ceilf(x1) - d->scissor[0],
			d->scissor[3] = (int32_t)ceilf(y1) - d->scissor[1];
			/*
			 * Pass only the [lo..hi] vertex slice this command's
			 * indices reach, shifting them via u.vofs = -lo so each
			 * vertex is uploaded once instead of O(cmds * verts).
			 */
			uint32_t first = cmd.VtxOffset;
			uint32_t lo = UINT32_MAX, hi = 0;
			const ImDrawIdx *idx =
				cl->IdxBuffer.Data + cmd.IdxOffset;
			for (unsigned k = 0; k < cmd.ElemCount; ++k) {
				uint32_t v = idx[k];
				if (v < lo)
					lo = v;
				if (v > hi)
					hi = v;
			}
			if (lo > hi || first + hi >= g_vtx.size())
				continue;
			d->data[0] = &g_vtx[first + lo];
			d->size[0] = (hi - lo + 1) * (uint32_t)sizeof(Vtx);
			d->indices = idx;
			d->index_size = sizeof(ImDrawIdx);
			d->count = cmd.ElemCount / 3;
			d->u.vofs = -(int32_t)lo;
			d->vertex_start = 0;
			gfx_draw(d);
		}
	}
	(void)w, (void)h;
}

/* --- the frame ------------------------------------------------------------ */

static int g_in_frame, g_in_present, g_up, g_stopped;
static int g_imgui_dirty; /* last ImGui frame had geometry or held capture */
static int g_imgui_active; /* ImGui is live and draining input events */
static int g_has_objects, g_has_d3d, g_has_imgui;
static int g_d3d_reset;
static uint32_t g_frame_w, g_frame_h;
static float g_last_mouse_x, g_last_mouse_y;
static int g_have_mouse;
static ImGuiErrorRecoveryState g_recover;
static ImGuiErrorRecoveryState g_addon_state;
static ImDrawList *g_objects; /* text objects and primitives, drawn under ImGui */

static void begin_imgui_frame(uint32_t w, uint32_t h);

extern "C" int xi_gui_in_frame(void)
{
	if (!g_stopped && g_in_present && !g_in_frame && g_frame_w &&
	    g_frame_h) {
		begin_imgui_frame(g_frame_w, g_frame_h);
		ImGui::ErrorRecoveryStoreState(&g_addon_state);
	}
	return g_in_frame;
}

static int has_visible_objects(void)
{
	for (const XiText *t : g_texts)
		if (t->visible && !t->text.empty())
			return 1;
	for (const XiPrim *p : g_prims)
		if (p->visible)
			return 1;
	return 0;
}

/*
 * The addons' Direct3D draws this frame (sprites, DrawPrimitiveUP, ID3DXFont).
 * Drawn at the end.
 */
static ImDrawList *g_d3d;
static uint32_t g_d3d_frame;

/* One draw list on its own, framed as ImDrawData frames it. */
static void render_list(ImDrawList *dl, uint32_t w, uint32_t h)
{
	ImDrawData dd;
	ImDrawList *lists[1] = { dl };
	dd.Valid = true;
	dd.CmdListsCount = 1;
	dd.CmdLists.Data = lists;
	dd.CmdLists.Size = dd.CmdLists.Capacity = 1;
	dd.DisplayPos = ImVec2(0, 0);
	dd.DisplaySize = ImVec2((float)w, (float)h);
	dd.FramebufferScale = ImGui::GetIO().DisplayFramebufferScale;
	render_draw_data(&dd, w, h);
	dd.CmdLists.Data = NULL;
	dd.CmdLists.Size = dd.CmdLists.Capacity = 0;
}

static void overlay(GfxTex *bb, uint32_t w, uint32_t h)
{
	if (!g_up)
		return;
	int has_obj = g_has_objects && g_objects && g_objects->CmdBuffer.Size;
	int has_d3d = g_has_d3d && g_d3d && g_d3d->CmdBuffer.Size;
	ImDrawData *dd = g_has_imgui ? ImGui::GetDrawData() : NULL;
	int has_im = dd && dd->CmdListsCount > 0 && dd->TotalVtxCount > 0;
	if (!has_obj && !has_d3d && !has_im)
		return;
	gfx_set_targets(bb, 0, 0, NULL);
	draw_setup(w, h);
	/* Text objects and primitives, in creation order. */
	if (has_obj)
		render_list(g_objects, w, h);
	/* Then the addons' Direct3D draws (d3d_ffi.c), in call order. */
	if (has_d3d) {
		render_list(g_d3d, w, h);
		if (has_im)
			draw_setup(w, h); /* their blend states undone */
	}
	if (has_im)
		render_draw_data(dd, w, h);
}

/*
 * Ashita's fonts: built-in Agave at 18 (the default), 24 and 32 pixels. Each
 * has Font Awesome 6's regular, brands and solid icons merged in, for the
 * addons' ICON_FA_* strings.
 */
static ImFont *add_ashita_fonts(ImFontAtlas *atlas)
{
	size_t n;
	const char *agave = xi_embedded("font/Agave-Regular", &n);
	if (!agave)
		return atlas->AddFontDefault();
	ImFont *first = NULL;
	static const float SIZES[] = { 18.0f, 24.0f, 32.0f };
	for (float size : SIZES) {
		ImFontConfig cfg;
		cfg.FontDataOwnedByAtlas = false;
		ImFont *f = atlas->AddFontFromMemoryTTF((void *)agave, (int)n,
							size, &cfg);
		if (!first)
			first = f;
		static const struct {
			const char *name;
			ImWchar lo, hi;
		} ICONS[] = { { "font/fa-regular-400", 0xe005, 0xf8ff },
			      { "font/fa-brands-400", 0xe007, 0xf8e8 },
			      { "font/fa-solid-900", 0xe005, 0xf8ff } };
		for (auto &ic : ICONS) {
			size_t in;
			const char *data = xi_embedded(ic.name, &in);
			if (!data)
				continue;
			static ImWchar ranges[3][3];
			ImWchar *r = ranges[&ic - ICONS];
			r[0] = ic.lo, r[1] = ic.hi, r[2] = 0;
			ImFontConfig mc;
			mc.MergeMode = true;
			mc.FontDataOwnedByAtlas = false;
			mc.GlyphMinAdvanceX = size;
			mc.GlyphRanges = r;
			atlas->AddFontFromMemoryTTF((void *)data, (int)in, size,
						    &mc);
		}
	}
	return first;
}

/*
 * ImGui's recoverable errors, where it repaired an addon's misuse. Each is
 * logged once, against the addon.
 */
static void imgui_error(ImGuiContext *, void *, const char *msg)
{
	Addon *a = xi_current();
	char key[300];
	snprintf(key, sizeof key, "imgui-error %s %s", a ? a->name : "?", msg);
	xi_log_once(key, "ImGui%s%s: %s", a ? " in " : "", a ? a->name : "",
		    msg);
}

extern "C" void xi_gui_init(void)
{
	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	GImGui->ErrorCallback = imgui_error;
	ImGuiIO &io = ImGui::GetIO();
	io.BackendRendererName = "xi-on-anything-gfx";
	io.BackendPlatformName = "xi-on-anything-sdl3";
	io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures |
			   ImGuiBackendFlags_RendererHasVtxOffset;
	/*
	 * No keyboard navigation. With it, any focused window (one clicked, or
	 * just shown) wants the whole keyboard, and the arrows, Enter and Space
	 * the game also gets would work its widgets. ImGui has the keyboard
	 * only while a widget is active (a text field) or a modal is open.
	 */
	io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
	static std::string ini;
	ini = std::string(xi_data_dir()) + "imgui.ini";
	io.IniFilename = ini.c_str();
	io.ConfigErrorRecovery = true;
	io.ConfigErrorRecoveryEnableAssert =
		false; /* an addon's misuse is logged, never fatal */
	io.ConfigErrorRecoveryEnableDebugLog =
		false; /* logged once per addon instead (xi_gui_addon_end) */
	io.ConfigErrorRecoveryEnableTooltip = false;
	ImGui::StyleColorsDark();
	g_default_font = add_ashita_fonts(io.Fonts);
	d3d8_set_overlay(overlay);
}

static void ensure_up(void)
{
	if (g_up)
		return;
	if (!xi_headless) {
		g_white =
			gfx_tex_create(GFX_TEX_2D, 21, 1, 1, 1, GFX_USE_SAMPLE);
		uint32_t px = 0xFFFFFFFFu;
		gfx_tex_upload(g_white, 0, 0, &px, 4);
	}
	g_objects = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
	g_d3d = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
	g_up = 1;
}

static int g_close_popups;

static void begin_imgui_frame(uint32_t w, uint32_t h)
{
	ensure_up();
	ImGuiIO &io = ImGui::GetIO();
	if (!g_imgui_active) {
		io.ClearInputKeys();
		io.AddMousePosEvent(g_have_mouse ? g_last_mouse_x : -FLT_MAX,
				    g_have_mouse ? g_last_mouse_y : -FLT_MAX);
	}
	/*
	 * w x h are the addons' pixels. Each is xi_ui_scale() back buffer
	 * pixels, so ImGui's text is made at that density (crisp, not
	 * stretched) and everything drawn is scaled up by it.
	 */
	float s = xi_ui_scale();
	io.DisplaySize = ImVec2((float)w, (float)h);
	io.DisplayFramebufferScale = ImVec2(s, s);
	static uint64_t last;
	uint64_t now = rt_monotonic_ns();
	io.DeltaTime = (g_imgui_active && last) ? (float)((now - last) / 1e9) :
						  1.0f / 60.0f;
	if (io.DeltaTime <= 0)
		io.DeltaTime = 1.0f / 60.0f;
	last = now;
	io.ConfigFlags &=
		~ImGuiConfigFlags_NavEnableKeyboard; /* even an addon's */
	ImGui::NewFrame();
	if (g_close_popups) /* Escape (xi_gui_key) */
		ImGui::ClosePopupsExceptModals(), g_close_popups = 0;
	ImGui::ErrorRecoveryStoreState(&g_recover);
	g_in_frame = 1;
}

extern "C" void xi_gui_begin(uint32_t w, uint32_t h)
{
	if (!w || !h)
		return;
	g_frame_w = w;
	g_frame_h = h;
	g_in_present = 1;
	++g_d3d_frame;
	g_d3d_reset = 0;
	g_has_d3d = 0;
	if (!modern_pad_window() && !xi_any_imgui_listener() &&
	    !has_visible_objects() && !g_imgui_dirty) {
		g_has_imgui = 0;
		g_has_objects = 0;
		g_imgui_active = 0;
		return;
	}
	begin_imgui_frame(w, h);
}

/*
 * Wraps each addon's drawing event. Anything it leaves open (a Begin without
 * its End, a style pushed and never popped) is closed before the next addon
 * draws, and logged once against it.
 */
extern "C" void xi_gui_addon_begin(void)
{
	if (g_in_frame)
		ImGui::ErrorRecoveryStoreState(&g_addon_state);
}

extern "C" void xi_gui_addon_end(Addon *a)
{
	if (!g_in_frame)
		return;
	ImGuiContext &g = *GImGui;
	int windows =
		g.CurrentWindowStack.Size - g_addon_state.SizeOfWindowStack;
	int ids = g.CurrentWindow ? g.CurrentWindow->IDStack.Size -
					    g_addon_state.SizeOfIDStack :
				    0;
	int styles = g.StyleVarStack.Size - g_addon_state.SizeOfStyleVarStack;
	int colors = g.ColorStack.Size - g_addon_state.SizeOfColorStack;
	if (windows || ids || styles || colors) {
		char key[128];
		snprintf(key, sizeof key, "imgui-unbalanced %s",
			 a ? a->name : "?");
		xi_log_once(
			key,
			"%s left ImGui unbalanced (windows %d, ids %d, style vars %d, colours %d): closed",
			a ? a->name : "?", windows, ids, styles, colors);
		ImGui::ErrorRecoveryTryToRecoverState(&g_addon_state);
	}
}

/*
 * This frame's text objects and primitives, in creation order. Built before
 * ImGui renders, so a new glyph size they ask for is baked into the atlas this
 * frame.
 */
static int build_objects(void)
{
	g_objects->_ResetForNewFrame();
	struct Item {
		uint32_t order;
		XiText *t;
		XiPrim *p;
	};
	static std::vector<Item> items;
	items.clear();
	for (XiText *t : g_texts)
		if (t->visible && !t->text.empty())
			items.push_back({ t->order, t, NULL });
	for (XiPrim *p : g_prims)
		if (p->visible)
			items.push_back({ p->order, NULL, p });
	if (items.empty())
		return 0;
	g_objects->PushClipRect(ImVec2(0, 0), ImGui::GetIO().DisplaySize);
	g_objects->PushTexture(ImGui::GetIO().Fonts->TexRef);
	if (items.size() > 1)
		std::sort(items.begin(), items.end(),
			  [](const Item &a, const Item &b) {
				  return a.order < b.order;
			  });
	for (const Item &it : items)
		if (it.t)
			draw_text(g_objects, it.t);
		else
			draw_prim(g_objects, it.p);
	return g_objects->VtxBuffer.Size > 0;
}

/*
 * The Gamepad window (F12 on a client without Config > Advanced,
 * host/modern.c). Each row is a game function or a stick axis. Its button or
 * axis is picked from a list, or by Record, which takes the next button pressed
 * on the controller. Every change is saved and applied at once.
 */
extern "C" void xi_gui_gamepad(void)
{
	if (!modern_pad_window())
		return;
	if (!g_in_frame) {
		if (!g_frame_w || !g_frame_h)
			return;
		begin_imgui_frame(g_frame_w, g_frame_h);
	}
	modern_pad_window_frame();
	ImGuiIO &io = ImGui::GetIO();
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f,
				       io.DisplaySize.y * 0.5f),
				ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	bool open = true;
	if (ImGui::Begin("Gamepad##xi_gamepad", &open,
			 ImGuiWindowFlags_NoCollapse |
				 ImGuiWindowFlags_AlwaysAutoResize)) {
		const char *dev = modern_pad_device();
		int rec = modern_pad_recording();
		if (!dev)
			ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f),
					   "No controller connected.");
		else
			ImGui::TextDisabled("%s", dev);
		int kind;
		const char *help;
		if (rec >= 0)
			ImGui::TextColored(
				ImVec4(1.0f, 0.85f, 0.3f, 1.0f),
				"%s: press it on the controller. Escape cancels.",
				modern_pad_row(rec, &kind, &help));
		else
			ImGui::TextDisabled(
				"Record, then press the button. F12 or Escape closes.");
		if (ImGui::BeginTable("rows", 3,
				      ImGuiTableFlags_SizingFixedFit)) {
			ImGui::TableSetupColumn(
				"function", ImGuiTableColumnFlags_WidthFixed,
				190.0f);
			ImGui::TableSetupColumn(
				"button", ImGuiTableColumnFlags_WidthFixed,
				150.0f);
			ImGui::TableSetupColumn(
				"actions", ImGuiTableColumnFlags_WidthFixed);
			for (int i = 0;; ++i) {
				const char *label =
					modern_pad_row(i, &kind, &help);
				if (!label)
					break;
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				if (!kind) {
					ImGui::Dummy(ImVec2(0, 4));
					ImGui::TextColored(ImVec4(0.6f, 0.75f,
								  1.0f, 1.0f),
							   "%s", label);
					continue;
				}
				ImGui::PushID(i);
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(label);
				if (help && *help && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", help);
				ImGui::TableSetColumnIndex(1);
				ImGui::SetNextItemWidth(-FLT_MIN);
				int cur = modern_pad_get(i);
				if (ImGui::BeginCombo(
					    "##v", rec == i ?
							   "..." :
							   modern_pad_choice(
								   i, cur))) {
					for (int c = 0,
						 n = modern_pad_choices(i);
					     c < n; ++c)
						if (ImGui::Selectable(
							    modern_pad_choice(
								    i, c),
							    c == cur))
							modern_pad_set(i, c);
					ImGui::EndCombo();
				}
				ImGui::TableSetColumnIndex(2);
				if (ImGui::Button(rec == i ? "Cancel" :
							     "Record"))
					modern_pad_record(rec == i ? -1 : i);
				ImGui::SameLine();
				if (ImGui::Button("Clear"))
					modern_pad_set(i, 0);
				ImGui::PopID();
			}
			ImGui::EndTable();
		}
	}
	ImGui::End();
	if (!open)
		modern_pad_window_set(0);
}

extern "C" void xi_gui_end(void)
{
	g_in_present = 0;
	if (!g_in_frame && (has_visible_objects() || g_has_d3d) && g_frame_w &&
	    g_frame_h)
		begin_imgui_frame(g_frame_w, g_frame_h);
	if (!g_in_frame) {
		g_has_imgui = 0;
		g_has_objects = 0;
		return;
	}
	/*
	 * Close whatever an addon left open (a Begin without its End, a push
	 * never popped) and log the error, so the frame ends cleanly.
	 */
	ImGui::ErrorRecoveryTryToRecoverState(&g_recover);
	g_has_objects = build_objects();
	ImGui::Render();
	g_in_frame = 0;
	ImDrawData *dd = ImGui::GetDrawData();
	if (dd && dd->Textures)
		for (ImTextureData *td : *dd->Textures)
			if (td->Status != ImTextureStatus_OK)
				update_texture(td);
	g_has_imgui = dd && dd->CmdListsCount > 0 && dd->TotalVtxCount > 0;
	ImGuiIO &io = ImGui::GetIO();
	g_imgui_dirty = g_has_imgui || g_has_objects || io.WantCaptureMouse ||
			io.WantCaptureKeyboard || io.WantTextInput ||
			(GImGui && GImGui->OpenPopupStack.Size > 0);
	g_imgui_active = g_imgui_dirty || xi_any_imgui_listener() ||
			 modern_pad_window();
}

/* --- input ---------------------------------------------------------------- */

static ImGuiKey imgui_key(SDL_Scancode sc)
{
	if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
		return (ImGuiKey)(ImGuiKey_A + (sc - SDL_SCANCODE_A));
	if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
		return (ImGuiKey)(ImGuiKey_1 + (sc - SDL_SCANCODE_1));
	if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12)
		return (ImGuiKey)(ImGuiKey_F1 + (sc - SDL_SCANCODE_F1));
	switch (sc) {
	case SDL_SCANCODE_0:
		return ImGuiKey_0;
	case SDL_SCANCODE_RETURN:
		return ImGuiKey_Enter;
	case SDL_SCANCODE_ESCAPE:
		return ImGuiKey_Escape;
	case SDL_SCANCODE_BACKSPACE:
		return ImGuiKey_Backspace;
	case SDL_SCANCODE_TAB:
		return ImGuiKey_Tab;
	case SDL_SCANCODE_SPACE:
		return ImGuiKey_Space;
	case SDL_SCANCODE_MINUS:
		return ImGuiKey_Minus;
	case SDL_SCANCODE_EQUALS:
		return ImGuiKey_Equal;
	case SDL_SCANCODE_LEFTBRACKET:
		return ImGuiKey_LeftBracket;
	case SDL_SCANCODE_RIGHTBRACKET:
		return ImGuiKey_RightBracket;
	case SDL_SCANCODE_BACKSLASH:
		return ImGuiKey_Backslash;
	case SDL_SCANCODE_SEMICOLON:
		return ImGuiKey_Semicolon;
	case SDL_SCANCODE_APOSTROPHE:
		return ImGuiKey_Apostrophe;
	case SDL_SCANCODE_GRAVE:
		return ImGuiKey_GraveAccent;
	case SDL_SCANCODE_COMMA:
		return ImGuiKey_Comma;
	case SDL_SCANCODE_PERIOD:
		return ImGuiKey_Period;
	case SDL_SCANCODE_SLASH:
		return ImGuiKey_Slash;
	case SDL_SCANCODE_CAPSLOCK:
		return ImGuiKey_CapsLock;
	case SDL_SCANCODE_INSERT:
		return ImGuiKey_Insert;
	case SDL_SCANCODE_HOME:
		return ImGuiKey_Home;
	case SDL_SCANCODE_PAGEUP:
		return ImGuiKey_PageUp;
	case SDL_SCANCODE_DELETE:
		return ImGuiKey_Delete;
	case SDL_SCANCODE_END:
		return ImGuiKey_End;
	case SDL_SCANCODE_PAGEDOWN:
		return ImGuiKey_PageDown;
	case SDL_SCANCODE_RIGHT:
		return ImGuiKey_RightArrow;
	case SDL_SCANCODE_LEFT:
		return ImGuiKey_LeftArrow;
	case SDL_SCANCODE_DOWN:
		return ImGuiKey_DownArrow;
	case SDL_SCANCODE_UP:
		return ImGuiKey_UpArrow;
	case SDL_SCANCODE_KP_ENTER:
		return ImGuiKey_KeypadEnter;
	case SDL_SCANCODE_LCTRL:
		return ImGuiKey_LeftCtrl;
	case SDL_SCANCODE_LSHIFT:
		return ImGuiKey_LeftShift;
	case SDL_SCANCODE_LALT:
		return ImGuiKey_LeftAlt;
	case SDL_SCANCODE_LGUI:
		return ImGuiKey_LeftSuper;
	case SDL_SCANCODE_RCTRL:
		return ImGuiKey_RightCtrl;
	case SDL_SCANCODE_RSHIFT:
		return ImGuiKey_RightShift;
	case SDL_SCANCODE_RALT:
		return ImGuiKey_RightAlt;
	case SDL_SCANCODE_RGUI:
		return ImGuiKey_RightSuper;
	default:
		return ImGuiKey_None;
	}
}

/*
 * Shift + left drag moves a text object or primitive that can take focus and is
 * not locked, as Ashita's font objects move.
 */
static XiText *g_drag_text;
static XiPrim *g_drag_prim;
static float g_drag_dx, g_drag_dy;

static int drag(int msg, int x, int y)
{
	if (msg == 0x201 && (SDL_GetModState() & SDL_KMOD_SHIFT)) {
		for (size_t i = g_texts.size(); i-- > 0;) {
			XiText *t = g_texts[i];
			if (!t->visible || t->locked || !t->can_focus ||
			    t->parent)
				continue;
			float w = t->ext_w, h = t->ext_h, ox, oy;
			text_origin(t, w, h, &ox, &oy, 0);
			if (x >= ox && y >= oy && x < ox + w && y < oy + h) {
				g_drag_text = t, g_drag_dx = x - t->x,
				g_drag_dy = y - t->y;
				return 1;
			}
		}
		for (size_t i = g_prims.size(); i-- > 0;) {
			XiPrim *p = g_prims[i];
			if (!p->visible || p->locked || !p->can_focus)
				continue;
			if (x >= p->x && y >= p->y &&
			    x < p->x + p->w * p->scale_x &&
			    y < p->y + p->h * p->scale_y) {
				g_drag_prim = p, g_drag_dx = x - p->x,
				g_drag_dy = y - p->y;
				return 1;
			}
		}
	}
	if (msg == 0x200 && (g_drag_text || g_drag_prim)) {
		if (g_drag_text)
			g_drag_text->x = x - g_drag_dx,
			g_drag_text->y = y - g_drag_dy;
		if (g_drag_prim)
			g_drag_prim->x = x - g_drag_dx,
			g_drag_prim->y = y - g_drag_dy;
		return 1;
	}
	if (msg == 0x202 && (g_drag_text || g_drag_prim)) {
		g_drag_text = NULL, g_drag_prim = NULL;
		return 1;
	}
	return 0;
}

extern "C" int xi_gui_mouse(int msg, int x, int y, int delta)
{
	g_last_mouse_x = (float)x;
	g_last_mouse_y = (float)y;
	g_have_mouse = 1;
	if (!ImGui::GetCurrentContext())
		return 0;
	if (!g_imgui_active && !g_in_frame)
		return drag(msg, x, y);
	ImGuiIO &io = ImGui::GetIO();
	io.AddMousePosEvent((float)x, (float)y);
	/*
	 * WantCaptureMouse comes from the last frame's mouse position. A press
	 * or wheel turn right after moving onto a window would go to the game,
	 * so also test the point against the windows.
	 */
	ImGuiWindow *over = NULL, *under_moving = NULL;
	if (msg != 0x200)
		ImGui::FindHoveredWindowEx(ImVec2((float)x, (float)y), true,
					   &over, &under_moving);
	int want = io.WantCaptureMouse || over != NULL;
	int taken = 0;
	switch (msg) {
	case 0x201:
	case 0x202:
		io.AddMouseButtonEvent(0, msg == 0x201);
		taken = want;
		break;
	case 0x204:
	case 0x205:
		io.AddMouseButtonEvent(1, msg == 0x204);
		taken = want;
		break;
	case 0x207:
	case 0x208:
		io.AddMouseButtonEvent(2, msg == 0x207);
		taken = want;
		break;
	case 0x20A:
		io.AddMouseWheelEvent(0, delta / 120.0f);
		taken = want;
		break;
	default:
		break;
	}
	if (drag(msg, x, y))
		taken = 1;
	return taken;
}

extern "C" int xi_gui_key(uint32_t scancode, int down, uint32_t dik)
{
	(void)dik;
	if (!ImGui::GetCurrentContext() || (!g_imgui_active && !g_in_frame))
		return 0;
	ImGuiIO &io = ImGui::GetIO();
	SDL_Keymod m = SDL_GetModState();
	io.AddKeyEvent(ImGuiMod_Ctrl, (m & SDL_KMOD_CTRL) != 0);
	io.AddKeyEvent(ImGuiMod_Shift, (m & SDL_KMOD_SHIFT) != 0);
	io.AddKeyEvent(ImGuiMod_Alt, (m & SDL_KMOD_ALT) != 0);
	io.AddKeyEvent(ImGuiMod_Super, (m & SDL_KMOD_GUI) != 0);
	int want = io.WantCaptureKeyboard || io.WantTextInput;
	ImGuiKey k = imgui_key((SDL_Scancode)scancode);
	/*
	 * Tab belongs to the game (targeting) unless ImGui has the keyboard. If
	 * ImGui also got it, Tab would move into the focused window's first
	 * text field and take the keyboard from there.
	 */
	if (k != ImGuiKey_None && (want || k != ImGuiKey_Tab || !down))
		io.AddKeyEvent(k, down != 0);
	/*
	 * Escape closes an open popup (a combo's list, a context menu), as
	 * keyboard navigation would.
	 */
	if (!want && down && k == ImGuiKey_Escape &&
	    GImGui->OpenPopupStack.Size > 0)
		return g_close_popups = 1;
	return want;
}

/*
 * The game's window gained or lost focus. On losing it, ImGui releases the keys
 * and buttons it holds, since the releases may never come, and a Shift drag
 * ends.
 */
extern "C" void xi_gui_focus(int on)
{
	if (!on)
		g_drag_text = NULL, g_drag_prim = NULL;
	if (!ImGui::GetCurrentContext() || (!g_imgui_active && !g_in_frame))
		return;
	ImGui::GetIO().AddFocusEvent(on != 0);
}

/*
 * The mouse left the game's window. No window of ours is under it, so the press
 * that brings focus back belongs to the game. Otherwise WantCaptureMouse would
 * keep the answer for the last position. Skipped while a button is held, so a
 * drag continues outside (a slider would jump to its end).
 */
extern "C" void xi_gui_mouse_leave(void)
{
	g_have_mouse = 0;
	if (ImGui::GetCurrentContext() && (g_imgui_active || g_in_frame) &&
	    !ImGui::IsAnyMouseDown())
		ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

extern "C" int xi_gui_text(const char *utf8)
{
	if (!ImGui::GetCurrentContext() || (!g_imgui_active && !g_in_frame))
		return 0;
	ImGuiIO &io = ImGui::GetIO();
	if (!io.WantTextInput)
		return 0;
	io.AddInputCharactersUTF8(utf8);
	return 1;
}

extern "C" int xi_gui_wants_keyboard(void)
{
	return (g_imgui_active || g_in_frame) && ImGui::GetCurrentContext() &&
	       ImGui::GetIO().WantCaptureKeyboard;
}
extern "C" int xi_gui_wants_mouse(void)
{
	return (g_imgui_active || g_in_frame) && ImGui::GetCurrentContext() &&
	       ImGui::GetIO().WantCaptureMouse;
}

extern "C" void xi_gui_stop(void)
{
	g_stopped = 1;
	g_up = 0;
	g_in_frame = 0;
	g_in_present = 0;
	g_imgui_dirty = 0;
	g_imgui_active = 0;
	g_has_objects = 0;
	g_has_d3d = 0;
	g_has_imgui = 0;
	g_d3d_reset = 0;
}

extern "C" void xi_gui_free_owned(Addon *a)
{
	for (size_t i = 0; i < g_texts.size();)
		if (g_texts[i]->owner == a) {
			delete g_texts[i];
			g_texts.erase(g_texts.begin() + (long)i);
		} else
			++i;
	for (size_t i = 0; i < g_prims.size();)
		if (g_prims[i]->owner == a) {
			delete g_prims[i];
			g_prims.erase(g_prims.begin() + (long)i);
		} else
			++i;
	std::vector<XiTex *> owned;
	for (auto &kv : g_tex)
		if (kv.second->owner == a)
			owned.push_back(kv.second);
	for (XiTex *t : owned)
		tex_free(t);
	if (g_drag_text && !text_of(g_drag_text->id))
		g_drag_text = NULL;
}

/* --- Direct3D from addons (d3d_ffi.c) ------------------------------------- */

/*
 * Addons' IDirect3DTexture8 objects are gui textures. The id is the low 32
 * bits of the object's address, which is what
 * `tonumber(ffi.cast('uint32_t', tex))` hands ImGui. d3d_ffi.c picks
 * addresses that cannot be a small id.
 *
 * Their draws go into one list, in call order: ID3DXSprite,
 * DrawPrimitiveUP, ID3DXFont, and font objects or primitives an addon
 * renders by hand. The list is drawn after the text objects and primitives
 * and before ImGui.
 */

extern "C" int xi_gui_d3d_texture_new(uint32_t id, int w, int h)
{
	if (!id || g_tex.count(id) || w <= 0 || h <= 0)
		return 0;
	XiTex *t = new XiTex();
	t->id = id;
	t->w = w, t->h = h;
	t->owner = xi_current();
	t->gpu = xi_headless ? NULL :
			       gfx_tex_create(GFX_TEX_2D, 21 /* A8R8G8B8 */,
					      (uint32_t)w, (uint32_t)h, 1,
					      GFX_USE_SAMPLE);
	g_tex[id] = t;
	return 1;
}

extern "C" void xi_gui_d3d_texture_upload(uint32_t id, const uint8_t *bgra,
					  int x, int y, int w, int h, int pitch)
{
	XiTex *t = tex_of(id);
	if (!t || !t->gpu || w <= 0 || h <= 0)
		return;
	if (x == 0 && y == 0 && w == t->w && h == t->h)
		gfx_tex_upload(t->gpu, 0, 0, bgra, (uint32_t)pitch);
	else
		gfx_tex_upload_rect(t->gpu, 0, 0, (uint32_t)x, (uint32_t)y,
				    (uint32_t)w, (uint32_t)h, bgra,
				    (uint32_t)pitch);
}

/* Free a texture d3d_ffi.c made. Its ids are never ImGui's own. */
extern "C" void xi_gui_d3d_texture_free(uint32_t id)
{
	XiTex *t = tex_of(id);
	if (t && (t->owner || id >= 0x01000000u))
		tex_free(t);
}

extern "C" int xi_gui_d3d_texture_exists(uint32_t id)
{
	return tex_of(id) != NULL;
}

extern "C" uint32_t xi_gui_d3d_frame(void)
{
	return g_d3d_frame;
}

/*
 * The blend state a run of draws asks for: (enable << 16) | (src << 8) | dst,
 * as D3DBLEND values.
 */
#define D3D_BLEND_DEFAULT ((1u << 16) | (5u << 8) | 6u)
static uintptr_t g_d3d_blend = D3D_BLEND_DEFAULT;

static void set_blend(const ImDrawList *, const ImDrawCmd *cmd)
{
	uintptr_t b = (uintptr_t)cmd->UserCallbackData;
	g_gd.pipe.blend = (uint8_t)((b >> 16) & 1);
	g_gd.pipe.src = (uint8_t)((b >> 8) & 0xFF);
	g_gd.pipe.dst = (uint8_t)(b & 0xFF);
	g_gd.pipe.op = 1;
}

static int d3d_ready(void)
{
	if (g_stopped || !ImGui::GetCurrentContext())
		return 0;
	ensure_up();
	if (!g_d3d)
		return 0;
	if (!g_d3d_reset) {
		ImGuiIO &io = ImGui::GetIO();
		if (g_frame_w && g_frame_h) {
			float s = xi_ui_scale();
			io.DisplaySize =
				ImVec2((float)g_frame_w, (float)g_frame_h);
			io.DisplayFramebufferScale = ImVec2(s, s);
		}
		g_d3d->_ResetForNewFrame();
		g_d3d->PushClipRect(ImVec2(0, 0), io.DisplaySize);
		g_d3d->PushTexture(io.Fonts->TexRef);
		g_d3d_blend = D3D_BLEND_DEFAULT;
		g_d3d_reset = 1;
	}
	g_has_d3d = 1;
	return 1;
}

static void d3d_blend(uintptr_t b)
{
	/*
	 * Each frame's list starts with the default state (render_list runs
	 * after draw_setup).
	 */
	if (g_d3d->CmdBuffer.Size <= 1 && g_d3d->CmdBuffer[0].ElemCount == 0)
		g_d3d_blend = D3D_BLEND_DEFAULT;
	if (b != g_d3d_blend) {
		g_d3d->AddCallback(set_blend, (void *)b);
		g_d3d_blend = b;
	}
}

extern "C" void xi_gui_d3d_triangles(uint32_t tex, const XiD3DVert *v,
				     uint32_t n, int blend, int src, int dst)
{
	if (!d3d_ready() || n < 3)
		return;
	d3d_blend(((uintptr_t)(blend ? 1 : 0) << 16) |
		  ((uintptr_t)(src & 0xFF) << 8) | (uintptr_t)(dst & 0xFF));
	XiTex *t = tex ? tex_of(tex) : NULL;
	/* Untextured: use the atlas's white pixel. */
	ImTextureRef ref = t ? ImTextureRef((ImTextureID)t->id) :
			       ImGui::GetIO().Fonts->TexRef;
	ImVec2 white = ImGui::GetIO().Fonts->TexUvWhitePixel;
	g_d3d->PushTexture(ref);
	n -= n % 3;
	for (uint32_t done = 0; done < n;) {
		uint32_t k = n - done > 30000 ? 30000 : n - done;
		g_d3d->PrimReserve((int)k, (int)k);
		for (uint32_t i = 0; i < k; ++i) {
			const XiD3DVert &s = v[done + i];
			ImU32 c = (s.argb & 0xFF00FF00u) |
				  ((s.argb & 0xFFu) << 16) |
				  ((s.argb >> 16) & 0xFFu);
			g_d3d->PrimWriteIdx((ImDrawIdx)g_d3d->_VtxCurrentIdx);
			g_d3d->PrimWriteVtx(ImVec2(s.x, s.y),
					    t ? ImVec2(s.u, s.v) : white, c);
		}
		done += k;
	}
	g_d3d->PopTexture();
}

extern "C" int xi_gui_d3d_text(const char *family, float size, int bold,
			       int italic, const char *utf8, size_t len,
			       float x, float y, uint32_t argb, float *w,
			       float *h, int draw)
{
	if (!ImGui::GetCurrentContext())
		return 0;
	ImFont *f =
		font_for(family && *family ? family : "Arial", bold, italic);
	if (!f)
		return 0;
	std::string s(utf8, len);
	ImVec2 sz = f->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str());
	if (w)
		*w = sz.x;
	if (h)
		*h = sz.y;
	if (draw && d3d_ready()) {
		d3d_blend(D3D_BLEND_DEFAULT);
		g_d3d->AddText(f, size, ImVec2(x, y), im_color(argb),
			       s.c_str());
	}
	return 1;
}

extern "C" void xi_gui_d3d_text_object(uint32_t id)
{
	XiText *t = text_of(id);
	if (t && d3d_ready() && !t->text.empty()) {
		d3d_blend(D3D_BLEND_DEFAULT);
		draw_text(g_d3d, t);
	}
}

extern "C" void xi_gui_d3d_prim_object(uint32_t id)
{
	XiPrim *p = prim_of(id);
	if (p && d3d_ready()) {
		d3d_blend(D3D_BLEND_DEFAULT);
		draw_prim(g_d3d, p);
	}
}

/* This frame's draw list, for tests: the number of commands and vertices. */
extern "C" void xi_gui_d3d_stats(uint32_t *cmds, uint32_t *verts)
{
	*cmds = (g_d3d && g_d3d_reset) ? (uint32_t)g_d3d->CmdBuffer.Size : 0;
	*verts = (g_d3d && g_d3d_reset) ? (uint32_t)g_d3d->VtxBuffer.Size : 0;
}

/*
 * A font family's file, found as the text objects find it (gdifont_ffi.c).
 * Returns 1 and the path, or 0.
 */
extern "C" int xi_gui_font_file(const char *family, int bold, int italic,
				char *out, size_t n)
{
	std::string p = font_file(family ? family : "", bold, italic);
	if (p.empty() || !n)
		return 0;
	snprintf(out, n, "%s", p.c_str());
	return 1;
}
