/*
 * Direct3D 8, D3DX and Win32 for addons' ffi (d3d_ffi.c, win32_ffi.c).
 *
 * Ashita's libs/d3d8 declares IDirect3DDevice8, IDirect3DTexture8,
 * ID3DXSprite and others with ffi.cdef and calls them through
 * `obj.lpVtbl`. It calls D3DX and Win32 as `ffi.C.<name>`.
 *
 * The host has no Direct3D. The game's lives in guest memory (d3d8.c). So
 * these are host objects: a struct whose first member points at a table of
 * host functions with the COM signatures, as the ffi declarations expect.
 * On x64 and arm64, __stdcall means nothing. What they draw goes into the
 * overlay (gui.cpp) in call order, after the text objects and primitives
 * and before ImGui.
 *
 * On POSIX, ffi.C.<name> is dlsym(RTLD_DEFAULT), so host64 exports the
 * functions (XI_FFI). On Windows, LuaJIT looks in the exe's exports first,
 * then kernel32, user32, gdi32 and the CRT. So host64.exe must export D3DX
 * (XI_FFI is __declspec(dllexport) there). The Win32 functions are the
 * real ones, and win32_ffi.c compiles to nothing.
 *
 * LuaJIT's ffi takes `long` as 32 bits, as on Windows (third_party/luajit
 * PATCHES.md). So every LONG, DWORD and D3DCOLOR here is int32_t or
 * uint32_t.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#define XI_FFI __declspec(dllexport)
#else
#define XI_FFI __attribute__((visibility("default"), used))
#endif

typedef struct lua_State lua_State;

/*
 * Adds these to the xi table on top of the stack: xi.d3d8_device() (the
 * device's host address, as a number), xi.d3d8_texture_id(tex) and
 * xi.d3d8_stats() (for tests).
 */
void xi_d3d_ffi_open(lua_State *L);
/* The one IDirect3DDevice8 addons see. */
void *xi_d3d8_device(void);

/* --- the overlay's side (gui.cpp) ----------------------------------------- */

typedef struct XiD3DVert {
	float x, y; /* back buffer pixels */
	float u, v;
	uint32_t argb; /* D3DCOLOR */
} XiD3DVert;

/*
 * Makes a texture with the given id, owned by the running addon. Returns 0
 * if the id is taken.
 */
int xi_gui_d3d_texture_new(uint32_t id, int w, int h);
/* Uploads a rectangle of B, G, R, A bytes (A8R8G8B8 in memory). */
void xi_gui_d3d_texture_upload(uint32_t id, const uint8_t *bgra, int x, int y,
			       int w, int h, int pitch);
void xi_gui_d3d_texture_free(uint32_t id);
int xi_gui_d3d_texture_exists(uint32_t id);
/* Counts the overlay's frames (a new one at each xi_gui_begin). */
uint32_t xi_gui_d3d_frame(void);
/*
 * Draws a list of n triangle vertices. tex is a gui texture, or 0 for
 * none. When blend is set, src and dst are D3DBLEND factors.
 */
void xi_gui_d3d_triangles(uint32_t tex, const XiD3DVert *v, uint32_t n,
			  int blend, int src, int dst);
/*
 * Measures text in a font family at size pixels into w and h. When draw is
 * set, also draws it at x, y.
 */
int xi_gui_d3d_text(const char *family, float size, int bold, int italic,
		    const char *utf8, size_t len, float x, float y,
		    uint32_t argb, float *w, float *h, int draw);
/*
 * Draws a text object or primitive now, into the same list. Used by
 * Ashita's ManualRender fonts.
 */
void xi_gui_d3d_text_object(uint32_t id);
void xi_gui_d3d_prim_object(uint32_t id);
/* Counts this frame's commands and vertices (for tests). */
void xi_gui_d3d_stats(uint32_t *cmds, uint32_t *verts);
/* A font family's file, as text objects find it. Returns 0 if none. */
int xi_gui_font_file(const char *family, int bold, int italic, char *out,
		     size_t n);

/*
 * Makes an A8R8G8B8 IDirect3DTexture8 from BGRA pixels with a w*4 pitch.
 * It holds one reference (d3d_ffi.c).
 */
void *xi_d3d_texture_bgra(const uint8_t *bgra, int w, int h);

/* --- images and formats (d3d_image.c) ------------------------------------- */

#define XI_FMT_DXT1 0x31545844u /* MAKEFOURCC('D','X','T','1') */
#define XI_FMT_DXT2 0x32545844u
#define XI_FMT_DXT3 0x33545844u
#define XI_FMT_DXT4 0x34545844u
#define XI_FMT_DXT5 0x35545844u

/* D3DXIMAGE_INFO's fields */
typedef struct XiImageInfo {
	uint32_t width, height, depth, mips, format, type, file_format;
} XiImageInfo;

/*
 * Decodes an image file to BGRA pixels, top-down, width*height*4 bytes.
 * The caller frees it. NULL on failure.
 */
uint8_t *xi_image_decode(const uint8_t *p, size_t n, XiImageInfo *info);
/* Bits per pixel of a D3DFORMAT we can lock, or 0 if we can't. */
int xi_fmt_bpp(uint32_t fmt);
/*
 * The bytes in one row (for DXT, a row of 4x4 blocks), and the number of
 * rows in a level h pixels high.
 */
uint32_t xi_fmt_pitch(uint32_t fmt, uint32_t w);
uint32_t xi_fmt_rows(uint32_t fmt, uint32_t h);
void xi_fmt_to_bgra(uint32_t fmt, const uint8_t *src, int pitch, int w, int h,
		    uint8_t *dst, int dpitch);
/* 0 for formats that can't be written (DXT). */
int xi_fmt_from_bgra(uint32_t fmt, const uint8_t *bgra, int spitch, int w,
		     int h, uint8_t *dst, int pitch);
void xi_bgra_resize(const uint8_t *s, int sw, int sh, int spitch, uint8_t *d,
		    int dw, int dh, int dpitch);

#ifdef __cplusplus
}
#endif
