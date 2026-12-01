/*
 * Characters on GX, PS2-style: tools/build_wii.py gxchars-test, on the host and
 * (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * A synthetic character mesh in guest memory as the game keeps an Os2 resource
 * (the guest's little-endian bytes on every host): rigid and two-bone
 * (weighted) vertices over 14 bones (more than GX's 10 matrices), remapped
 * bones, duplicates, a mirrored copy (mirror bones and axes), texture
 * coordinates and an index buffer of triangle lists and a strip. Checked:
 *  - the cache's copy (gxc_build): counts, bones after the remap, the
 *    coordinates to the bit, the palette to the bit;
 *  - the skin (gxc_skin) against the game's arithmetic written out here from
 *    the values the mesh was made of (not read back from guest memory): every
 *    vertex of both passes;
 *  - the cache's lifetime: found again, made again when its resource changes,
 *    dropped when the guest memory it was read from is freed or a buffer of it
 *    is released or written, the least recently drawn given up past the cap,
 *    the dropped ones (and their display lists) freed three frames on;
 *  - the picture: the mesh drawn by xiwl's Direct3D 8 device on wl/gxsoft the
 *    old way (the game's skinned buffer: a vertex buffer of the guest's floats,
 *    the game's index buffer) and the new way (gxc_skin's arrays and the
 *    cache's coordinates through wl_d3d8_external_*, each draw a display list
 *    recorded once and called, then gathered), and the back end's fallback
 *    (gfx_native.h: the draw's vertex range copied as the guest's, its indices
 *    rebased): the frames compared byte by byte (the stated tolerance: none);
 *    the indices read with gfx_native.h as gfx_gx.c does;
 *  - host/gxchars.c's glue around the game's draw (its own guest addresses,
 *    tests/wii/gxchars_stub/build.h; the game's draw, the back end and d3d8.c
 *    stood in for): a mesh taken (the game's draw run with its skin skipped and
 *    a tag of our arrays, the arrays the skin's, the coordinates written back
 *    at their build, arrays past the ring from the heap and freed once the GPU
 *    is past them), a mesh left whose draw would skip its skin drawn with it
 *    forced from the actor's palette (and the game's state put back), the dry
 *    check on the level of detail's frames.
 * The last line: "gxchars-test: <n> checks passed" or the failures' count.
 */
#include <math.h>

#include "wii_frame_log.h"
#include "wii_wide.h" /* (FFXI_WII_WIDESCREEN=1: the 16:9 run, g_bw) */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h" /* (tests/wii/gxchars_stub: the addresses gxchars.c reads) */
#include "d3d8.h"
#include "gfx.h"
#include "gfx_native.h"
#include "guest.h"
#include "gxchars.h"
#include "gxchars_core.h"
#include "runtime.h"

#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

enum {
	MEM = 1u << 20,
	NB = 14,
	ROWS = 10,
	COLS = 10,
	NR = 40,
	NW = ROWS * COLS - NR,
	ND = 12,
	TOTAL = NR + NW + ND,
	RES = 0x1000,
	VBUF = 0x2000,
	COUNTS = 0x2100,
	REMAP = 0x2200,
	DUP = 0x2400,
	DESC = 0x3000,
	SRC = 0x8000,
	UVMEM = 0x20000,
	PAL = 0x30000,
	IB = 0x40000,
	VB = 0x50000,
	TEX = 0x90000,
	/*
	 * (the fallback's copies: guest memory the device reads, 0x2000 a draw,
	 * 18 of them)
	 */
	FB = 0xA0000,
	IB_IFACE = 0x7000,
	UV_IFACE = 0x7100,
	W = 256,
	/*
	 * (FFXI_WII_WIDESCREEN=1: a 16:9 back buffer of 342 x 192 drawn
	 * anamorphic into the EFB's 256 columns)
	 */
	WW = 342,
	H = 192,
};
/* the back buffer's width: W, or WW in the 16:9 run */
static uint32_t g_bw = W;
enum {
	LIST_INDICES = (ROWS - 1) * (COLS - 1) * 6,
	STRIP_INDICES = 2 * COLS,
	INDICES = LIST_INDICES + STRIP_INDICES,
};

static int g_checks, g_fails;
static void check(int ok, const char *what)
{
	++g_checks;
	if (!ok) {
		++g_fails;
		printf("FAIL %s\n", what);
	}
}

/*
 * the synthetic mesh
 */
static float g_bone[NB][16]; /* the palette (D3D row-major) */
static float g_srig[NR][6]; /* a rigid vertex's source */
/* a weighted one's: xa ya za wa nxa nya nza, xb yb zb wb nxb nyb nzb */
static float g_swgt[NW][14];
static uint16_t g_desc[NR + NW][2];
static uint16_t g_remap[128];
static uint16_t g_dup[ND];
static float g_uv[TOTAL][2];
static uint16_t g_idx[INDICES];

static uint32_t rnd_state = 12345;
static float rnd(void) /* 0..1 */
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return (float)((rnd_state >> 8) & 0xFFFF) / 65535.0f;
}

static void make_bones(void)
{
	for (int b = 0; b < NB; ++b) {
		float a = 0.3f * (float)b, c = cosf(a), s = sinf(a),
		      k = 0.8f + 0.03f * (float)b;
		float *m = g_bone[b];

		memset(m, 0, 64);
		/* a turn about y then a little about x, scaled, moved */
		m[0] = c * k;
		m[2] = -s * k;
		m[4] = 0.1f * s * k;
		m[5] = k;
		m[6] = 0.1f * c * k;
		m[8] = s * k;
		m[9] = -0.1f * k;
		m[10] = c * k;
		m[12] = 0.05f * (float)(b % 5) - 0.1f,
		m[13] = 0.04f * (float)(b % 3), m[14] = 0.02f * (float)b,
		m[15] = 1.0f;
	}
}

static uint16_t desc_of(uint32_t raw_bone, uint32_t raw_mirror, uint32_t axis)
{
	return (uint16_t)(raw_bone | raw_mirror << 7 | axis << 14);
}

static void make_mesh(void)
{
	for (int k = 0; k < 128; ++k)
		g_remap[k] = (uint16_t)((k * 5 + 3) % NB);
	for (int i = 0; i < NR + NW; ++i) {
		int r = i / COLS, c = i % COLS;
		float x = -1.2f + 2.4f * (float)c / (COLS - 1),
		      y = -1.0f + 2.0f * (float)r / (ROWS - 1);
		float z = 0.25f * sinf(2.0f * x) * cosf(1.5f * y);
		float nx = 0.2f * rnd() - 0.1f, ny = 0.2f * rnd() - 0.1f,
		      nz = -1.0f;
		if (i < NR) {
			float *s = g_srig[i];

			s[0] = x, s[1] = y, s[2] = z, s[3] = nx, s[4] = ny,
			s[5] = nz;
			g_desc[i][0] = desc_of((uint32_t)(i % NB),
					       (uint32_t)((i + 3) % NB),
					       (uint32_t)(i % 4));
			g_desc[i][1] = 0;
		} else {
			float w = 0.55f + 0.4f * rnd();
			float *s = g_swgt[i - NR];

			s[0] = w * x, s[1] = w * y, s[2] = w * z, s[3] = w,
			s[4] = w * nx, s[5] = w * ny, s[6] = w * nz;
			s[7] = (1 - w) * (x + 0.02f), s[8] = (1 - w) * y,
			s[9] = (1 - w) * z, s[10] = 1 - w;
			s[11] = (1 - w) * nx, s[12] = (1 - w) * ny,
			s[13] = (1 - w) * nz;
			g_desc[i][0] = desc_of((uint32_t)(i % NB),
					       (uint32_t)((i + 5) % NB),
					       (uint32_t)((i + 1) % 4));
			g_desc[i][1] = desc_of((uint32_t)((i * 7 + 2) % NB),
					       (uint32_t)((i + 9) % NB),
					       (uint32_t)((i + 2) % 4));
		}
	}
	for (int k = 0; k < ND; ++k)
		g_dup[k] = (uint16_t)(k * 7 + 4);
	for (int i = 0; i < TOTAL; ++i) {
		int s = i < NR + NW ? i : g_dup[i - NR - NW];

		g_uv[i][0] = (float)(s % COLS) / (COLS - 1) * 2.0f,
		g_uv[i][1] = (float)(s / COLS) / (ROWS - 1) + 0.001f * (float)i;
	}
	/*
	 * the lists' triangles (a duplicate in place of its vertex here and
	 * there), then a strip of the first two rows
	 */
	int k = 0;

	for (int r = 0; r + 1 < ROWS; ++r)
		for (int c = 0; c + 1 < COLS; ++c) {
			int a = r * COLS + c, b = a + 1, d = a + COLS,
			    e = d + 1, tri[6] = { a, b, d, b, e, d };
			for (int j = 0; j < 6; ++j, ++k) {
				int v = tri[j];

				for (int q = 0; q < ND; ++q)
					if (g_dup[q] == v && ((k + q) & 1))
						v = NR + NW + q;
				g_idx[k] = (uint16_t)v;
			}
		}
	for (int c = 0; c < COLS; ++c) {
		g_idx[k++] = (uint16_t)(COLS + c);
		g_idx[k++] = (uint16_t)c;
	}
}

/* the guest's bytes of it: the resource's header and what it points at */
static void write_guest(void)
{
	memset(rt_guest_base, 0, MEM);
	wr8(RES + 0x30, 0), wr8(RES + 0x32, 0x80), wr8(RES + 0x33, 0),
		wr8(RES + 0x34, 1);
	wr32(RES + 0x36, 0x2800); /* (the command stream: not read here) */
	wr32(RES + 0x3c, REMAP), wr32(RES + 0x42, COUNTS),
		wr32(RES + 0x48, DESC), wr32(RES + 0x4e, SRC),
		wr32(RES + 0x5e, VBUF);
	wr16(COUNTS, NR);
	wr16(COUNTS + 2, NW);
	wr32(VBUF + 0x40, IB_IFACE), wr32(VBUF + 0x4c, UV_IFACE),
		wr32(VBUF + 0x5c, DUP), wr32(VBUF + 0x60, ND),
		wr8(VBUF + 0x68, 1);
	for (int k = 0; k < 128; ++k)
		wr16(REMAP + 2 * k, g_remap[k]);
	for (int i = 0; i < NR + NW; ++i) {
		wr16(DESC + 4 * i, g_desc[i][0]);
		wr16(DESC + 4 * i + 2, g_desc[i][1]);
	}
	for (int i = 0; i < NR; ++i)
		for (int c = 0; c < 6; ++c)
			wrf32(SRC + 24 * i + 4 * c, g_srig[i][c]);
	for (int i = 0; i < NW; ++i) {
		uint32_t r = SRC + 24 * NR + 56 * i;
		const float *s = g_swgt[i];

		for (int c = 0; c < 4; ++c) {
			wrf32(r + 8 * c, s[c]);
			wrf32(r + 8 * c + 4, s[7 + c]);
		}
		for (int c = 0; c < 3; ++c) {
			wrf32(r + 32 + 8 * c, s[4 + c]);
			wrf32(r + 32 + 8 * c + 4, s[11 + c]);
		}
	}
	for (int k = 0; k < ND; ++k)
		wr16(DUP + 2 * k, g_dup[k]);
	for (int i = 0; i < TOTAL; ++i) {
		wrf32(UVMEM + 8 * i, g_uv[i][0]);
		wrf32(UVMEM + 8 * i + 4, g_uv[i][1]);
	}
	for (int b = 0; b < NB; ++b)
		for (int c = 0; c < 16; ++c)
			wrf32(PAL + 64 * b + 4 * c, g_bone[b][c]);
	for (int i = 0; i < INDICES; ++i)
		wr16(IB + 2 * i, g_idx[i]);
}

/*
 * the game's skin, from the values the mesh was made of (f_1002f1d0's: v M
 * per bone, the weights in the source)
 */
static const float SIGN[4][3] = { { 1, 1, 1 },
				  { -1, 1, 1 },
				  { 1, -1, 1 },
				  { 1, 1, -1 } };

static void ref_term(const float *v4, const float *n3, uint16_t d, int pass,
		     float *p, float *n)
{
	uint32_t b = g_remap[pass ? (d >> 7) & 0x7f : d & 0x7f] & 0xff;
	const float *sg = SIGN[pass ? d >> 14 : 0];
	const float *M = g_bone[b];
	float x = v4[0] * sg[0], y = v4[1] * sg[1], z = v4[2] * sg[2],
	      w = v4[3];
	float nx = n3[0] * sg[0], ny = n3[1] * sg[1], nz = n3[2] * sg[2];

	for (int c = 0; c < 3; ++c) {
		p[c] = x * M[c] + y * M[4 + c] + z * M[8 + c] + w * M[12 + c];
		n[c] = nx * M[c] + ny * M[4 + c] + nz * M[8 + c];
	}
}

static void ref_skin(int pass, float (*pos)[3], float (*nrm)[3])
{
	for (int i = 0; i < NR + NW; ++i) {
		if (i < NR) {
			float v4[4] = { g_srig[i][0], g_srig[i][1],
					g_srig[i][2], 1.0f };
			ref_term(v4, g_srig[i] + 3, g_desc[i][0], pass, pos[i],
				 nrm[i]);
		} else {
			const float *s = g_swgt[i - NR];
			float pa[3], na[3], pb[3], nb[3];

			ref_term(s, s + 4, g_desc[i][0], pass, pa, na);
			ref_term(s + 7, s + 11, g_desc[i][1], pass, pb, nb);
			for (int c = 0; c < 3; ++c)
				pos[i][c] = pa[c] + pb[c],
				nrm[i][c] = na[c] + nb[c];
		}
	}
	for (int k = 0; k < ND; ++k)
		for (int c = 0; c < 3; ++c)
			pos[NR + NW + k][c] = pos[g_dup[k]][c],
				      nrm[NR + NW + k][c] = nrm[g_dup[k]][c];
}

static uint32_t asu32(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static float fword(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}

/*
 * the cache's copy and the skin
 */
static uint32_t g_released;
static void release(void *list)
{
	++g_released;
	free(list);
}

static void test_build_and_skin(void)
{
	struct GxcMesh m;

	check(gxc_build(&m, RES, UVMEM, TOTAL * 8) == 1,
	      "gxc_build takes the mesh");
	check(m.nr == NR && m.nw == NW && m.nd == ND && m.total == TOTAL,
	      "counts");
	check(m.ib == IB_IFACE && m.uv == UV_IFACE, "the buffers' interfaces");
	int bones_ok = 1, axes_ok = 1;
	uint32_t maxb = 0;

	for (int i = 0; i < NR + NW; ++i) {
		uint16_t da = g_desc[i][0], db = i < NR ? da : g_desc[i][1];
		uint8_t want[4] = { (uint8_t)g_remap[da & 0x7f],
				    (uint8_t)g_remap[db & 0x7f],
				    (uint8_t)g_remap[(da >> 7) & 0x7f],
				    (uint8_t)g_remap[(db >> 7) & 0x7f] };
		bones_ok &= !memcmp(m.bones + 4 * i, want, 4);
		axes_ok &= m.axes[i] == (uint8_t)((da >> 14) | (db >> 14) << 2);
		for (int k = 0; k < 4; ++k)
			maxb = want[k] > maxb ? want[k] : maxb;
	}
	check(bones_ok, "bones after the remap");
	check(axes_ok, "mirror axes");
	check(m.maxbone == maxb && maxb >= 10,
	      "the largest bone (past GX's ten matrices)");
	int uv_ok = 1;

	for (int i = 0; i < TOTAL; ++i)
		uv_ok &= fword(m.tex[2 * i]) == g_uv[i][0] &&
			 fword(m.tex[2 * i + 1]) == g_uv[i][1];
	check(uv_ok,
	      "texture coordinates to the bit (little-endian guest floats as the host's)");
	check(((uintptr_t)m.tex & 31) == 0, "the coordinates 32-byte aligned");
	{
		/*
		 * W4-6: each duplicate listed once, under the vertex it copies,
		 * in order; the lists end where the duplicates do
		 */
		int once = m.dstart[0] == 0 && m.dstart[NR + NW] == ND;
		static uint8_t seen[ND + 1];

		memset(seen, 0, sizeof(seen));
		for (uint32_t v = 0; v < NR + NW; ++v)
			for (uint32_t k = m.dstart[v]; k < m.dstart[v + 1];
			     ++k) {
				uint32_t o = m.dto[k];

				once &= o >= NR + NW && o < NR + NW + ND &&
					!seen[o - NR - NW]++ &&
					m.dupof[o - NR - NW] == v;
			}
		for (int k = 0; k < ND; ++k)
			once &= seen[k] == 1;
		check(once,
		      "the duplicates' lists: each duplicate once, under the vertex it copies");
		float b[6], b0[6];
		static float pp[TOTAL * 3], nn[TOTAL * 3];

		gxc_skin_scalar(&m, g_bone[0], NB, 0, pp, nn, b);
		memcpy(b0, b, sizeof(b0));
		check(b[0] <= b[3] && b[1] <= b[4] && b[2] <= b[5],
		      "the box's min under its max");
		{
			/*
			 * the box to the bit: the min and max of the skinned
			 * positions (the duplicates repeat them)
			 */
			float r[6] = { 1e30f,  1e30f,  1e30f,
				       -1e30f, -1e30f, -1e30f };
			for (uint32_t v = 0; v < TOTAL; ++v)
				for (int c = 0; c < 3; ++c) {
					const float x = pp[3 * v + c];

					r[c] = x < r[c] ? x : r[c],
					r[3 + c] = x > r[3 + c] ? x : r[3 + c];
				}
			check(!memcmp(r, b, sizeof(r)),
			      "the box is the positions' min and max, to the bit");
		}
	}
	static float pal[NB * 16];

	gxc_palette(PAL, NB, pal);
	check(!memcmp(pal, g_bone, sizeof(pal)), "the palette to the bit");
	static float pos[TOTAL * 3], nrm[TOTAL * 3];
	static float rp[TOTAL][3], rn[TOTAL][3];

	for (int pass = 0; pass < 2; ++pass) {
		float box[6];

		gxc_skin(&m, pal, NB, pass, pos, nrm, box);
		ref_skin(pass, rp, rn);
		float worst = 0, lo[3] = { 1e30f, 1e30f, 1e30f },
		      hi[3] = { -1e30f, -1e30f, -1e30f };
		for (int i = 0; i < TOTAL; ++i)
			for (int c = 0; c < 3; ++c) {
				float dp = fabsf(pos[3 * i + c] - rp[i][c]),
				      dn = fabsf(nrm[3 * i + c] - rn[i][c]);
				worst = dp > worst ? dp : worst,
				worst = dn > worst ? dn : worst;
				lo[c] = rp[i][c] < lo[c] ? rp[i][c] : lo[c],
				hi[c] = rp[i][c] > hi[c] ? rp[i][c] : hi[c];
			}
		printf("skin pass %d: %d vertices, the largest difference from the game's arithmetic %g\n",
		       pass, TOTAL, (double)worst);
		check(worst == 0.0f,
		      pass ? "the mirrored pass's skin, to the bit" :
			     "the skin, to the bit");
		check(box[0] == lo[0] && box[4] == hi[1] && box[5] == hi[2],
		      "the positions' box");
	}
	/*
	 * skinps (C3): the paired singles' operations (as fmaf here), dcbz's
	 * plan (a memset of each line here) and the dry check
	 */
	{
		char why[160];

		check(gxc_skinps_selftest(why, sizeof(why)) == 1,
		      "skinps: the self-test");
		check(gxc_skinps_set(1, why, sizeof(why)) == 0 &&
			      gxc_skinps_get() == 1,
		      "skinps: set");
		static float _Alignas(32) pa[2][TOTAL * 3 + 64],
			na[2][TOTAL * 3 + 64], pz[TOTAL * 3 + 64],
			nz[TOTAL * 3 + 64];
		gxc_skinps_dry(1);
		for (int pass = 0; pass < 2; ++pass) {
			float box[6], boxz[6], boxs[6];
			/*
			 * gxc_skin on the lever: against the game's arithmetic,
			 * a few ulps
			 */
			memset(pa[pass], 0x7f, sizeof(pa[pass]));
			memset(na[pass], 0x7f, sizeof(na[pass]));
			gxc_skin(&m, pal, NB, pass, pa[pass], na[pass], box);
			ref_skin(pass, rp, rn);
			float worst = 0;

			for (int i = 0; i < TOTAL; ++i)
				for (int c = 0; c < 3; ++c) {
					float dp = fabsf(pa[pass][3 * i + c] -
							 rp[i][c]),
					      dn = fabsf(na[pass][3 * i + c] -
							 rn[i][c]);
					worst = dp > worst ? dp : worst,
					worst = dn > worst ? dn : worst;
				}
			printf("skinps pass %d: the largest difference from the game's arithmetic %g\n",
			       pass, (double)worst);
			check(worst <= 5e-6f,
			      pass ? "skinps: the mirrored pass within a few ulps of the game's" :
				     "skinps: within a few ulps of the game's");
			/*
			 * the dcbz plan: the same bits as without it, the words
			 * past the array untouched, no word left unwritten
			 */
			memset(pz, 0x7f, sizeof(pz));
			memset(nz, 0x7f, sizeof(nz));
			gxc_skinps_skin(&m, pal, NB, pass, pz, nz, boxz, 0, 1);
			memset(pa[pass], 0x7f, sizeof(pa[pass]));
			memset(na[pass], 0x7f, sizeof(na[pass]));
			gxc_skinps_skin(&m, pal, NB, pass, pa[pass], na[pass],
					boxs, 0, 0);
			check(!memcmp(pz, pa[pass], sizeof(pz)) &&
				      !memcmp(nz, na[pass], sizeof(nz)) &&
				      !memcmp(boxz, boxs, sizeof(boxz)),
			      "skinps: with the lines zeroed ahead, the same bits as without");
			int guard = 1;

			for (int i = TOTAL * 3; i < TOTAL * 3 + 64; ++i)
				guard &= asu32(pz[i]) == 0x7f7f7f7fu &&
					 asu32(nz[i]) == 0x7f7f7f7fu;
			int written = 1;

			for (int i = 0; i < TOTAL * 3; ++i)
				written &= asu32(pz[i]) != 0x7f7f7f7fu &&
					   asu32(nz[i]) != 0x7f7f7f7fu;
			check(guard && written,
			      "skinps: no line zeroed past the array, every word written");
		}
		/*
		 * a total whose last line is partial (109 vertices: 1308
		 * bytes): that line is not zeroed, nothing past it is touched
		 */
		{
			struct GxcMesh m2 = m;

			m2.nd = ND - 3;
			m2.total = NR + NW + ND - 3;
			/*
			 * (its duplicates' lists for the fewer: the skin writes
			 * a vertex's duplicates from its registers)
			 */
			uint16_t *ds2 =
				(uint16_t *)calloc((size_t)(NR + NW) + 2, 2);
			uint16_t *dt2 = (uint16_t *)calloc((size_t)ND + 2, 2);

			for (uint32_t k = 0; k < m2.nd; ++k)
				ds2[m2.dupof[k] + 1]++;
			for (uint32_t v = 0; v < NR + NW; ++v)
				ds2[v + 1] = (uint16_t)(ds2[v + 1] + ds2[v]);
			for (uint32_t v = 0, at = 0; v < NR + NW; ++v)
				for (uint32_t k = 0; k < m2.nd; ++k)
					if (m2.dupof[k] == v)
						dt2[at++] =
							(uint16_t)(NR + NW + k);
			m2.dstart = ds2;
			m2.dto = dt2;
			const int w2 = 3 * (int)m2.total;
			float box2[6];

			memset(pz, 0x7f, sizeof(pz));
			memset(nz, 0x7f, sizeof(nz));
			gxc_skinps_skin(&m2, pal, NB, 0, pz, nz, box2, 0, 1);
			int guard2 = 1, written2 = 1;

			for (int i = w2; i < TOTAL * 3 + 64; ++i)
				guard2 &= asu32(pz[i]) == 0x7f7f7f7fu &&
					  asu32(nz[i]) == 0x7f7f7f7fu;
			for (int i = 0; i < w2; ++i)
				written2 &= asu32(pz[i]) != 0x7f7f7f7fu &&
					    asu32(nz[i]) != 0x7f7f7f7fu;
			check(guard2 && written2,
			      "skinps: a partial last line is not zeroed past the array, every word written");
			free(ds2);
			free(dt2);
		}
		struct GxcSkinPsStats st;

		gxc_skinps_stats(&st);
		printf("skinps dry: %u passes, %u mismatches, largest difference position %g, normal %g\n",
		       st.dry_passes, st.dry_mismatch, (double)st.dry_pos,
		       (double)st.dry_nrm);
		check(st.dry_passes == 2 && st.dry_mismatch == 0,
		      "skinps: the dry check compared two passes, 0 mismatches");
		gxc_skinps_dry(0);
		check(gxc_skinps_set(0, why, sizeof(why)) == 0 &&
			      gxc_skinps_get() == 0,
		      "skinps: back off");
		float box[6];

		gxc_skin(&m, pal, NB, 0, pos, nrm, box);
		ref_skin(0, rp, rn);
		int same = 1;

		for (int i = 0; i < TOTAL; ++i)
			for (int c = 0; c < 3; ++c)
				same &= pos[3 * i + c] == rp[i][c] &&
					nrm[3 * i + c] == rn[i][c];
		check(same, "skinps off: the scalar skin to the bit as before");
	}
	void **a = gxc_group(&m, 0, 6, 4);
	void **b = gxc_group(&m, 6, 6, 4);

	check(a && b && a != b && gxc_group(&m, 0, 6, 4) == a &&
		      gxc_group(&m, 0, 6, 5) != a,
	      "a slot a draw");
	*a = malloc(8);
	g_released = 0;
	gxc_free(&m, release);
	check(g_released == 1, "a mesh's display lists released with it");
	/* refused: an Os2 of another kind, flags, too few coordinates */
	wr8(RES + 0x30, 2);
	check(!gxc_build(&m, RES, UVMEM, TOTAL * 8), "a kind 2 refused");
	wr8(RES + 0x30, 0);
	wr8(RES + 0x32, 0x81);
	check(!gxc_build(&m, RES, UVMEM, TOTAL * 8), "flags refused");
	wr8(RES + 0x32, 0x80);
	check(!gxc_build(&m, RES, UVMEM, TOTAL * 8 - 8),
	      "a UV buffer too small refused");
}

static void test_cache(void)
{
	struct GxcCache *c = (struct GxcCache *)calloc(1, sizeof(*c));

	gxc_cache_init(c, 1u << 20, release);
	int built;
	uint32_t frame = 1;

	gxc_cache_frame(c, frame);
	struct GxcMesh *m =
		gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(m && built && c->n == 1 && c->bytes == m->bytes,
	      "built and kept");
	struct GxcMesh *again =
		gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(again == m && !built, "found again");
	/*
	 * the resource changed under it (another mesh loaded where it was):
	 * made again
	 */
	wr32(VBUF + 0x4c, UV_IFACE + 4);
	struct GxcMesh *m2 =
		gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(m2 && built && c->stale == 1 && c->n == 1,
	      "made again when its resource holds another");
	wr32(VBUF + 0x4c, UV_IFACE);
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	*gxc_group(m, 0, 3, 4) =
		malloc(8); /* (a display list of the back end's) */
	/*
	 * freed memory it was read from: elsewhere nothing, its source a drop
	 */
	check(gxc_cache_freed(c, 0x90000, 0xA0000) == 0 && c->n == 1,
	      "a free elsewhere: kept");
	check(gxc_cache_freed(c, SRC + 100, SRC + 104) == 1 && c->n == 0,
	      "its source freed: dropped");
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(gxc_cache_buffer(c, 0x12345678) == 0 && c->n == 1,
	      "another buffer released: kept");
	check(gxc_cache_buffer(c, IB_IFACE) == 1 && c->n == 0,
	      "its index buffer released: dropped");
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(gxc_cache_buffer(c, UV_IFACE) == 1 && c->n == 0,
	      "its coordinates' buffer written: dropped");
	/* the dropped ones freed three frames on, their lists released then */
	g_released = 0;
	gxc_cache_frame(c, frame + 1);
	gxc_cache_frame(c, frame + 2);
	check(g_released == 0 && c->grave,
	      "the dropped kept while GX may read them");
	gxc_cache_frame(c, frame + 3);
	check(g_released >= 1 && !c->grave,
	      "freed three frames on, their lists released");
	/*
	 * the least recently drawn given up past the cap: a second resource (a
	 * copy of the first's header elsewhere)
	 */
	frame += 3;
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	uint32_t one = m->bytes;

	c->cap_bytes = one * 2 + one / 2;
	for (uint32_t k = 0; k < 0x62; ++k)
		wr8(RES + 0x100 + k, rd8(RES + k));
	frame++;
	gxc_cache_frame(c, frame);
	struct GxcMesh *other =
		gxc_cache_get(c, RES + 0x100, UVMEM, TOTAL * 8, frame, &built);
	check(other && built && c->n == 2, "two meshes under the cap");
	for (uint32_t k = 0; k < 0x62; ++k)
		wr8(RES + 0x200 + k, rd8(RES + k));
	frame++;
	gxc_cache_frame(c, frame);
	/* (drawn this frame: kept) */
	(void)gxc_cache_get(c, RES + 0x100, UVMEM, TOTAL * 8, frame, &built);
	struct GxcMesh *third =
		gxc_cache_get(c, RES + 0x200, UVMEM, TOTAL * 8, frame, &built);
	check(third && built && c->n == 2 && c->evicted == 1,
	      "the least recently drawn given up for a third");
	check(gxc_cache_get(c, RES + 0x100, UVMEM, TOTAL * 8, frame, &built) &&
		      !built,
	      "the one drawn this frame kept");
	gxc_cache_clear(c);
	for (int k = 0; k < GXC_GRAVE_FRAMES; ++k)
		gxc_cache_frame(c, ++frame);
	check(c->n == 0 && c->bytes == 0 && !c->grave, "cleared and freed");
	free(c);
}

/*
 * the cache's cases the reviews asked for
 */
static void test_cache_more(void)
{
	struct GxcCache *c = (struct GxcCache *)calloc(1, sizeof(*c));

	gxc_cache_init(c, 1u << 20, release);
	int built;
	uint32_t frame = 1;

	gxc_cache_frame(c, frame);
	struct GxcMesh *m =
		gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(m && built, "built");
	/*
	 * a free of each range it was read from drops it: the descriptors, the
	 * duplicates, the remap table
	 */
	static const struct {
		uint32_t at;
		const char *what;
	} ranges[] = { { DESC + 4 * (NR + NW) - 2,
			 "its descriptors freed: dropped" },
		       { DUP + 2 * ND - 2, "its duplicates freed: dropped" },
		       { REMAP + 2, "its bones' remap table freed: dropped" },
		       { RES + 0x40, "its resource's header freed: dropped" } };
	for (unsigned int k = 0; k < ARRAY_SIZE(ranges); ++k) {
		m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
		check(m && c->n == 1, "kept");
		check(gxc_cache_freed(c, ranges[k].at, ranges[k].at + 2) == 1 &&
			      c->n == 0,
		      ranges[k].what);
	}
	/*
	 * the heap's last block (its end not known: host64.c gives all above
	 * it)
	 */
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	check(gxc_cache_freed(c, SRC + 24 * NR + 56 * NW, 0xFFFFFFFFu) == 0 &&
		      c->n == 1,
	      "a last block past it: kept");
	check(gxc_cache_freed(c, SRC + 8, 0xFFFFFFFFu) == 1 && c->n == 0,
	      "a last block holding part of it: dropped");
	/*
	 * what gxc_same checks: the counts, the duplicates' count and table,
	 * the remap table and the flags
	 */
	static const struct {
		uint32_t at, size, value;
		const char *what;
	} keys[] = {
		{ COUNTS, 2, NR - 1, "the rigid count changed: made again" },
		{ COUNTS + 2, 2, NW - 1,
		  "the weighted count changed: made again" },
		{ VBUF + 0x60, 4, ND - 1,
		  "the duplicates' count changed: made again" },
		{ VBUF + 0x5c, 4, DUP + 0x40,
		  "the duplicates' table moved: made again" },
		{ RES + 0x3c, 4, REMAP + 0x40,
		  "the remap table moved: made again" },
		{ RES + 0x32, 1, 0x00, "the remap flag cleared: made again" }
	};
	for (unsigned int k = 0; k < ARRAY_SIZE(keys); ++k) {
		m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
		uint32_t stale = c->stale,
			 was = keys[k].size == 1 ? rd8(keys[k].at) :
			       keys[k].size == 2 ? rd16(keys[k].at) :
						   rd32(keys[k].at);
		if (keys[k].size == 1)
			wr8(keys[k].at, (uint8_t)keys[k].value);
		else if (keys[k].size == 2)
			wr16(keys[k].at, (uint16_t)keys[k].value);
		else
			wr32(keys[k].at, keys[k].value);
		struct GxcMesh *m2 =
			gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
		check(c->stale == stale + 1 && (!m2 || built), keys[k].what);
		if (keys[k].size == 1)
			wr8(keys[k].at, (uint8_t)was);
		else if (keys[k].size == 2)
			wr16(keys[k].at, (uint16_t)was);
		else
			wr32(keys[k].at, was);
	}
	/*
	 * never a mesh drawn this frame given up for room: two drawn this
	 * frame, a third refused
	 */
	gxc_cache_clear(c);
	for (int k = 0; k < GXC_GRAVE_FRAMES; ++k)
		gxc_cache_frame(c, ++frame);
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	uint32_t one = m->bytes;

	c->cap_bytes = one * 2 + one / 2;
	for (uint32_t k = 0; k < 0x62; ++k) {
		wr8(RES + 0x100 + k, rd8(RES + k));
		wr8(RES + 0x200 + k, rd8(RES + k));
	}
	struct GxcMesh *b =
		gxc_cache_get(c, RES + 0x100, UVMEM, TOTAL * 8, frame, &built);
	uint32_t evicted = c->evicted;
	struct GxcMesh *third =
		gxc_cache_get(c, RES + 0x200, UVMEM, TOTAL * 8, frame, &built);
	check(b && !third && c->n == 2 && c->evicted == evicted,
	      "a mesh drawn this frame never given up: the third refused");
	/*
	 * the bitmaps made again: a free where only a dropped mesh was read no
	 * longer goes through every bucket
	 */
	gxc_cache_clear(c);
	for (int k = 0; k < GXC_GRAVE_FRAMES; ++k)
		gxc_cache_frame(c, ++frame);
	m = gxc_cache_get(c, RES, UVMEM, TOTAL * 8, frame, &built);
	for (uint32_t k = 0; k < 0x62; ++k)
		/* (another mesh, its header alone in another 64 KB) */
		wr8(0x60000 + k, rd8(RES + k));
	m = gxc_cache_get(c, 0x60000, UVMEM, TOTAL * 8, frame, &built);
	check(m && built && c->n == 2 &&
		      gxc_cache_freed(c, 0x60040, 0x60042) == 1 && c->n == 1,
	      "the other dropped by a free");
	uint32_t scans = c->scans;
	(void)gxc_cache_freed(c, 0x60000, 0x60004);
	check(c->scans == scans + 1 && c->n == 1,
	      "the dropped mesh's page still marked: a scan");
	while (++frame % GXC_REMARK_FRAMES)
		gxc_cache_frame(c, frame);
	gxc_cache_frame(c, frame);
	scans = c->scans;
	(void)gxc_cache_freed(c, 0x60000, 0x60004);
	check(c->scans == scans && c->n == 1,
	      "the bitmaps made again from the meshes kept: no scan");
	check(gxc_cache_freed(c, SRC, SRC + 4) == 1 && c->n == 0,
	      "the one kept still dropped by a free of its source");
	gxc_cache_clear(c);
	for (int k = 0; k < GXC_GRAVE_FRAMES; ++k)
		gxc_cache_frame(c, ++frame);
	free(c);
	write_guest();
}

/*
 * host/gxchars.c's glue, the game's draw and the back end stood in for
 */
enum {
	MODEL = 0xD0000,
	RES2 = 0xD1000,
	VBUF2 = 0xD2000,
	/* (a coordinates' buffer too small: the mesh refused by the cache) */
	UV_SMALL = 0x7200,
	/*
	 * the game's skinned buffers' interfaces: position, normal, then the
	 * mirrored pass's
	 */
	VB_POS = 0x7300,
	VB_NRM = 0x7304,
	VB_MPOS = 0x7308,
	VB_MNRM = 0x730c,
	GAME_VB = 0xB0000, /* their memory (the dry check reads it) */
	PAL_OTHER = 0xC0000,
	SENTINEL_PAL = 0x12340,
};

static struct D3d8NativeTag *g_tag;
/* the GPU's frame now, and the last it is past */
static uint32_t g_gpu_frame, g_gpu_retired;
/* the backend's written() of TOTAL * 8 bytes (the coordinates) */
static uint32_t g_written_tex;
static char g_log[8192];
static uint64_t g_now;
static struct {
	int calls, tagged;
	uint8_t sf, b8;
	uint32_t pal;
	int arrays_ok;
} g_game;

void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	size_t at = strlen(g_log);

	if (at < sizeof(g_log) - 1)
		vsnprintf(g_log + at, sizeof(g_log) - at, fmt, ap);
	va_end(ap);
}
uint64_t rt_monotonic_ns(void)
{
	return g_now;
}
void d3d8_native_tag(struct D3d8NativeTag *t)
{
	g_tag = t;
}
static void be_release(void *list)
{
	free(list);
}
static void be_written(const void *p, uint32_t bytes)
{
	(void)p;
	g_written_tex += bytes == TOTAL * 8;
}
static uint32_t be_gpu_frame(void)
{
	return g_gpu_frame;
}
static int be_gpu_retired(uint32_t f)
{
	return (int32_t)(g_gpu_retired - f) >= 0;
}
static const struct D3d8NativeBackend g_be = { be_release, be_written,
					       be_gpu_frame, be_gpu_retired,
					       NULL };
const struct D3d8NativeBackend *d3d8_native_backend_get(void)
{
	return &g_be;
}
static void (*g_hook)(uint32_t);
void d3d8_set_buffer_hook(void (*fn)(uint32_t iface))
{
	g_hook = fn;
}
uint32_t d3d8_world_vmem(uint32_t iface, uint32_t *size)
{
	static const uint32_t mem[][3] = {
		{ UV_IFACE, UVMEM, TOTAL * 8 },
		{ UV_SMALL, UVMEM, 8 },
		{ VB_POS, GAME_VB, TOTAL * 12 },
		{ VB_NRM, GAME_VB + 0x2000, TOTAL * 12 },
		{ VB_MPOS, GAME_VB + 0x4000, TOTAL * 12 },
		{ VB_MNRM, GAME_VB + 0x6000, TOTAL * 12 },
		{ IB_IFACE, IB, INDICES * 2 }
	};
	for (unsigned int k = 0; k < ARRAY_SIZE(mem); ++k)
		if (mem[k][0] == iface)
			return *size = mem[k][2], mem[k][1];
	return *size = 0, 0;
}

static int g_model_on;
static void model_da20(Guest *g);
/*
 * the game's mesh draw: what it was given; with a tag, our arrays against the
 * skin of the palette it was given
 */
static void fake_draw(Guest *g)
{
	(void)g;
	g_game.calls++;
	g_game.sf = rd8(FFXI_SCENE_SKIN_FORCE), g_game.b8 = rd8(MODEL + 0xb8),
	g_game.pal = rd32(FFXI_SCENE_PALETTE);
	g_game.tagged = g_tag != NULL;
	g_game.arrays_ok = 0;
	if (g_tag) {
		static float rp[TOTAL][3], rn[TOTAL][3];
		int ok = g_tag->ib == IB_IFACE && g_tag->vb[0] == VB_POS &&
			 g_tag->vb[1] == VB_MPOS && g_tag->pass[0] &&
			 g_tag->pass[1];
		for (int pass = 0; pass < 2 && ok; ++pass) {
			const struct GfxNative *x = g_tag->pass[pass];

			ref_skin(pass, rp, rn);
			ok &= x->nverts == TOTAL &&
			      ((uintptr_t)x->pos & 31) == 0 &&
			      ((uintptr_t)x->nrm & 31) == 0 && x->committed &&
			      !*x->committed;
			for (int i = 0; i < TOTAL && ok; ++i)
				for (int c = 0; c < 3; ++c)
					ok &= fword(x->pos[3 * i + c]) ==
						      rp[i][c] &&
					      fword(x->nrm[3 * i + c]) ==
						      rn[i][c];
			for (int i = 0; i < TOTAL && ok; ++i)
				ok &= fword(x->tex[2 * i]) == g_uv[i][0];
		}
		g_game.arrays_ok = ok;
	}
	if (g_model_on) {
		model_da20(g);
		/*
		 * (its ret 0x18, as the game's draw returns through the wrap)
		 */
		g->esp += 4 + 0x18;
	}
}
const GuestFn rt_orig_mesh_draw = fake_draw;

static void glue_guest(void)
{
	write_guest();
	wr32(VBUF + 0x44, VB_POS), wr32(VBUF + 0x48, VB_NRM),
		wr32(VBUF + 0x50, VB_MPOS), wr32(VBUF + 0x54, VB_MNRM);
	/*
	 * a second mesh like the first, its coordinates' buffer too small for
	 * it
	 */
	for (uint32_t k = 0; k < 0x62; ++k)
		wr8(RES2 + k, rd8(RES + k));
	for (uint32_t k = 0; k < 0x70; ++k)
		wr8(VBUF2 + k, rd8(VBUF + k));
	wr32(RES2 + 0x5e, VBUF2);
	wr32(VBUF2 + 0x4c, UV_SMALL);
	wr32(FFXI_SCENE_PALETTE, SENTINEL_PAL);
	wr32(FFXI_SCENE_BONES, NB);
}

/* the "[gxchars]" line's number after `key` (-1: none) */
static long log_num(const char *key)
{
	const char *p = strstr(g_log, key);

	return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static void next_frame(void)
{
	g_gpu_frame++;
	gxchars_frame();
}

static void test_glue(void)
{
	Guest g;

	memset(&g, 0, sizeof(g));
	glue_guest();
	setenv("FFXI_GX_CHARS", "1", 1);
	setenv("FFXI_GX_CHARS_LOG", "1", 1);
	/* (a ring too small for the mesh's arrays: from the heap) */
	setenv("FFXI_GX_CHARS_RING_KB", "4", 1);
	gxchars_setup(1);
	check(gxchars_on(), "stage A on");
	next_frame();
	/*
	 * taken: the game's draw run with its skin skipped and our arrays
	 * tagged
	 */
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	memset(&g_game, 0, sizeof(g_game));
	int r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);

	check(r == 1 && g_game.calls == 1 && g_game.tagged && g_game.sf == 0 &&
		      g_game.b8 == 1,
	      "taken: the game's draw with its skin skipped, tagged");
	check(g_game.arrays_ok,
	      "taken: the tag's arrays the skin of the actor's palette, both passes, to the bit");
	check(rd8(FFXI_SCENE_SKIN_FORCE) == 1 && !g_tag &&
		      rd32(FFXI_SCENE_PALETTE) == SENTINEL_PAL,
	      "taken: the game's state put back");
	check(g_written_tex == 1,
	      "the coordinates written back at their build");
	/*
	 * left: its coordinates too small (the cache refuses it), its draw
	 * would skip its skin: forced, the actor's palette
	 */
	wr8(FFXI_SCENE_SKIN_FORCE, 0);
	wr8(MODEL + 0xb8, 1);
	memset(&g_game, 0, sizeof(g_game));
	r = gxchars_mesh_draw(&g, RES2, MODEL, PAL_OTHER, NB);
	check(r == 1 && g_game.calls == 1 && !g_game.tagged && g_game.sf == 1 &&
		      g_game.pal == PAL_OTHER,
	      "left, its skin skipped: drawn with it forced from the actor's own palette");
	check(rd8(FFXI_SCENE_SKIN_FORCE) == 0 &&
		      rd32(FFXI_SCENE_PALETTE) == SENTINEL_PAL,
	      "left: the game's state put back");
	/*
	 * left where the game skins it itself, or never has: the caller's draw
	 * as it is
	 */
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	memset(&g_game, 0, sizeof(g_game));
	check(gxchars_mesh_draw(&g, RES2, MODEL, PAL_OTHER, NB) == 0 &&
		      g_game.calls == 0,
	      "left, skinned by the game anyway: its own draw");
	wr8(FFXI_SCENE_SKIN_FORCE, 0);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES2, MODEL, PAL_OTHER, NB) == 0 &&
		      g_game.calls == 0,
	      "left, never skinned (+0xb8 0): its own draw");
	wr8(MODEL + 0xb8, 1);
	check(gxchars_mesh_draw(&g, RES2, MODEL, 0, 0) == 0 &&
		      g_game.calls == 0,
	      "left, never taken, its actor's palette unknown: its own draw");
	/*
	 * a palette refused (none at all) for a mesh taken before: its own draw
	 * (nothing to skin it from)
	 */
	wr32(FFXI_SCENE_PALETTE, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, 0, 0) == 0 && g_game.calls == 0,
	      "no palette at all: its own draw");
	wr32(FFXI_SCENE_PALETTE, SENTINEL_PAL);
	/*
	 * the heap's blocks: held while the GPU is not past them, freed after
	 */
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	check(strstr(g_log, "[gxchars]") != NULL, "the log line");
	long held = log_num("KB from the heap (");

	check(held > 0,
	      "the arrays from the heap held while the GPU may read them");
	check(log_num("of the left, ") == 1,
	      "one left drawn with its skin forced, counted");
	g_gpu_retired = g_gpu_frame;
	next_frame();
	next_frame();
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	check(log_num("KB from the heap (") == 0,
	      "freed once the GPU is past them");
	/*
	 * W4-1: a heap that refuses the 64 KB block gives the mesh's own size
	 * (counted), one that refuses that too leaves the mesh to the game's
	 * skin (forced), counted by the ring's reason
	 */
	{
		/*
		 * (the arrays of one pass 2,752 bytes: a ring of 4 KB holds the
		 * first pass only)
		 */
		gxc_alloc32_fail_above = 3500;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		memset(&g_game, 0, sizeof(g_game));
		r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
		check(r == 1 && g_game.tagged && g_game.arrays_ok,
		      "a refused 64 KB block: the mesh's own size from the heap, taken");
		gxc_alloc32_fail_above = 1000;
		next_frame();
		memset(&g_game, 0, sizeof(g_game));
		wr8(FFXI_SCENE_SKIN_FORCE, 0);
		wr8(MODEL + 0xb8, 1);
		r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
		check(r == 1 && !g_game.tagged && g_game.sf == 1,
		      "no memory for the arrays: the game's skin forced (the mesh still drawn)");
		gxc_alloc32_fail_above = 0;
		g_now += 3000000000ull;
		g_log[0] = 0;
		next_frame();
		check(strstr(g_log, "blocks, 1 of them at the mesh's size") !=
			      NULL,
		      "the log: one block at the mesh's own size");
		check(strstr(g_log, "ring full 1 (refused 1)") != NULL ||
			      strstr(g_log, "ring full 2 (refused 1)") != NULL,
		      "the log: the arrays refused counted by the ring's reason");
		check(log_num("arrays ") >= 1,
		      "the log: the refused arrays are the left 'arrays' count");
		g_gpu_retired = g_gpu_frame;
		next_frame();
		next_frame();
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
	}
	/*
	 * host/levers.inc's gxchars lever: paused, a mesh taken before is given
	 * up and drawn once with its skin forced (its skinned buffers hold no
	 * pose of the game's), then the game's own draw; back, taken again
	 */
	check(gxchars_pause(1) == 0 && gxchars_paused(), "paused");
	wr8(FFXI_SCENE_SKIN_FORCE, 0);
	wr8(MODEL + 0xb8, 1);
	memset(&g_game, 0, sizeof(g_game));
	r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
	check(r == 1 && g_game.calls == 1 && !g_game.tagged && g_game.sf == 1 &&
		      g_game.pal == PAL,
	      "paused: a mesh taken before drawn once by the game with its skin forced, the actor's palette");
	check(rd8(FFXI_SCENE_SKIN_FORCE) == 0 &&
		      rd32(FFXI_SCENE_PALETTE) == SENTINEL_PAL,
	      "paused: the game's state put back");
	memset(&g_game, 0, sizeof(g_game));
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 0 &&
		      g_game.calls == 0,
	      "paused: then the game's own draw");
	/*
	 * a mesh the cache lost before the pause (not in it: another resource):
	 * its first draw since the pause on a level of detail frame has its
	 * skin forced as left() would, from the actor's palette; then the
	 * game's own draw
	 */
	memset(&g_game, 0, sizeof(g_game));
	r = gxchars_mesh_draw(&g, RES + 0x800, MODEL, PAL, NB);
	check(r == 1 && g_game.calls == 1 && !g_game.tagged && g_game.sf == 1 &&
		      g_game.pal == PAL,
	      "paused: a mesh the cache lost, its first draw since the pause forced from the actor's palette");
	memset(&g_game, 0, sizeof(g_game));
	check(gxchars_mesh_draw(&g, RES + 0x800, MODEL, PAL, NB) == 0 &&
		      g_game.calls == 0,
	      "paused: then that mesh the game's own too");
	check(gxchars_pause(0) == 0 && !gxchars_paused(), "back");
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	memset(&g_game, 0, sizeof(g_game));
	r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
	check(r == 1 && g_game.tagged && g_game.arrays_ok,
	      "back: taken again, our arrays");
	g_gpu_retired = g_gpu_frame;
	next_frame();
	next_frame();
	next_frame();
	next_frame();
	/*
	 * the dry check on the level of detail's frames: the game's buffers
	 * from before against ours from the actor's palette now (the same
	 * palette: no difference; another pose since: one)
	 */
	setenv("FFXI_GX_CHARS", "0", 1);
	setenv("FFXI_GX_CHARS_DRY", "1", 1);
	gxchars_setup(1);
	static float rp[TOTAL][3], rn[TOTAL][3];

	for (int pass = 0; pass < 2; ++pass) {
		ref_skin(pass, rp, rn);
		for (int i = 0; i < TOTAL; ++i)
			for (int c = 0; c < 3; ++c) {
				wrf32(GAME_VB + 0x4000 * (uint32_t)pass +
					      12 * i + 4 * c,
				      rp[i][c]);
				wrf32(GAME_VB + 0x2000 +
					      0x4000 * (uint32_t)pass + 12 * i +
					      4 * c,
				      rn[i][c]);
			}
	}
	next_frame();
	wr8(FFXI_SCENE_SKIN_FORCE, 0);
	wr8(MODEL + 0xb8, 1);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1,
	      "dry: drawn by the game");
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	const char *lod = strstr(g_log, "level of detail's frames ");

	check(lod &&
		      strtol(lod + strlen("level of detail's frames "), NULL,
			     10) == 2 &&
		      strstr(lod, "position 0, normal 0"),
	      "dry: the level of detail's frame compared, no difference from the same palette");
	wrf32(PAL + 12 * 4, 5.0f); /* (bone 0 moved since the game's skin) */
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1,
	      "dry: drawn by the game");
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	lod = strstr(g_log, "level of detail's frames ");
	check(lod && !strstr(lod, "position 0, normal 0"),
	      "dry: the level of detail's frame differs once the actor's palette moved");
	wrf32(PAL + 12 * 4, g_bone[0][12]);
	unsetenv("FFXI_GX_CHARS_DRY"), unsetenv("FFXI_GX_CHARS"),
		unsetenv("FFXI_GX_CHARS_LOG"),
		unsetenv("FFXI_GX_CHARS_RING_KB");
	write_guest();
}

/*
 * stage B (FFXI_GX_CHARS=2): the walk against a model of f_1002dc10
 * The device stood in for by a
 * simulated state the walk's host setters (d3d8_host_*) and the model's calls
 * both set; the model written from f_1002dc10's instructions on its own: the
 * prologue, the skin's gate, the mesh's state, the hide flags, each record (the
 * lights scaled and through the SetLight wrapper with the windowed factor,
 * AMBIENT, the environment map's two ways, TFACTOR) and each draw (the shader,
 * the streams, the indices, the mirrored half, the counters, the index
 * outputs). Stage A and stage B (the walk, its groups) from the same start:
 * every draw's device state, the end's, and the guest's writes the same.
 */
enum {
	STREAM = 0xD4000,
	STACK = 0xE2000,
	TEXMGR = 0xE2400,
	TEXOBJ_A =
		0xE2500, /* texture objects: +0x40 the interface, else +0x44 */
	TEXOBJ_B = 0xE2600,
	TEXOBJ_E = 0xE2700, /* the environment's */
	TEXOBJ_R = 0xE2800, /* the reflection's */
	/* [ENV_TEX] -> ENV_P; [ENV_P] -> ENV_Q; [ENV_Q + 0x30] -> TEXOBJ_E */
	ENV_P = 0xE2900,
	ENV_Q = 0xE2a00,
	DEV = 0xE3000,
	M_COPY = 0xE4000, /* (the model's SetLight wrapper's copy) */
	HEAP = 0xF0000,
	VSH = 0x7601,
	TEX_IF_A = 0x7500,
	TEX_IF_B = 0x7501,
	TEX_IF_E = 0x7502,
	TEX_IF_R = 0x7503,
};

/* the simulated device's state */
struct Sim {
	uint32_t rs[256], tss[8][32], tex[8], light[8][26], xf17[16], stream[4],
		stride[4], ib, base, vs;
};
static struct Sim g_sim;
static uint32_t g_sim_calls;
void d3d8_host_rs(uint32_t i, uint32_t v)
{
	g_sim.rs[i & 255] = v;
	++g_sim_calls;
}
void d3d8_host_tss(uint32_t s, uint32_t t, uint32_t v)
{
	g_sim.tss[s & 7][t & 31] = v;
	++g_sim_calls;
}
void d3d8_host_texture(uint32_t s, uint32_t i)
{
	g_sim.tex[s & 7] = i;
	++g_sim_calls;
}
void d3d8_host_light(uint32_t k, const uint32_t w[26])
{
	memcpy(g_sim.light[k & 7], w, 104);
	++g_sim_calls;
}
void d3d8_host_transform(uint32_t ts, const uint32_t w[16])
{
	if (ts == 0x11)
		memcpy(g_sim.xf17, w, 64);
	++g_sim_calls;
}
/* (the palette dry check's device matrices: none here) */
void d3d8_host_get_transform(uint32_t ts, uint32_t w[16])
{
	memset(w, 0, 64);
	(void)ts;
}
void d3d8_host_stream(uint32_t s, uint32_t vb, uint32_t stride)
{
	g_sim.stream[s & 3] = vb;
	g_sim.stride[s & 3] = stride;
	++g_sim_calls;
}
void d3d8_host_indices(uint32_t ib, uint32_t base)
{
	g_sim.ib = ib;
	g_sim.base = base;
	++g_sim_calls;
}
void d3d8_host_vs(uint32_t h)
{
	g_sim.vs = h;
	++g_sim_calls;
}
int d3d8_native_shape_ok(uint32_t vs)
{
	return vs == VSH;
}
uint32_t d3d8_world_index_size(uint32_t iface)
{
	return iface == IB_IFACE ? 2u : 0u;
}
int d3d8_get_render_state(uint32_t rs, uint32_t *v)
{
	return *v = g_sim.rs[rs & 255], 1;
}
int d3d8_native_needs_box(void)
{
	return 0;
}
uint32_t d3d8_state_bytes(void)
{
	return (uint32_t)sizeof(struct Sim);
}
void d3d8_state_save(void *out)
{
	memcpy(out, &g_sim, sizeof(g_sim));
}
void d3d8_state_load(const void *in)
{
	memcpy(&g_sim, in, sizeof(g_sim));
}
void d3d8_state_hold(const void *in, int hold)
{
	(void)in;
	(void)hold;
}
int d3d8_state_diff(const void *a, const void *b, char *what, size_t n)
{
	const struct Sim *x = (const struct Sim *)a, *y = (const struct Sim *)b;

	for (int i = 0; i < 256; ++i)
		if (x->rs[i] != y->rs[i])
			return snprintf(what, n, "rs[%d] %08x/%08x", i,
					x->rs[i], y->rs[i]),
			       1;
	for (int s = 0; s < 8; ++s)
		for (int t = 0; t < 32; ++t)
			if (x->tss[s][t] != y->tss[s][t])
				return snprintf(what, n,
						"tss[%d][%d] %08x/%08x", s, t,
						x->tss[s][t], y->tss[s][t]),
				       1;
	if (memcmp(x->tex, y->tex, sizeof(x->tex)))
		return snprintf(what, n, "textures"), 1;
	for (int k = 0; k < 8; ++k)
		for (int w = 0; w < 26; ++w)
			if (x->light[k][w] != y->light[k][w])
				return snprintf(what, n,
						"light[%d] word %d %08x/%08x",
						k, w, x->light[k][w],
						y->light[k][w]),
				       1;
	if (memcmp(x->xf17, y->xf17, 64))
		return snprintf(what, n, "TEXTURE1"), 1;
	if (memcmp(x->stream, y->stream, 16) ||
	    memcmp(x->stride, y->stride, 16) || x->ib != y->ib ||
	    x->base != y->base || x->vs != y->vs)
		return snprintf(what, n, "streams, indices or shader"), 1;
	return n ? (void)(what[0] = 0) : (void)0, 0;
}
int d3d8_state_diff_unlit(const void *a, const void *b, char *what, size_t n)
{
	/* (what an unlit draw of one colour cannot show made equal first) */
	struct Sim x = *(const struct Sim *)a, y = *(const struct Sim *)b;

	x.rs[139] = y.rs[139] = 0;
	memset(x.tex, 0, sizeof(x.tex));
	memset(y.tex, 0, sizeof(y.tex));
	memset(x.light, 0, sizeof(x.light));
	memset(y.light, 0, sizeof(y.light));
	memset(x.xf17, 0, sizeof(x.xf17));
	memset(y.xf17, 0, sizeof(y.xf17));
	x.tss[0][2] = y.tss[0][2] = x.tss[0][5] = y.tss[0][5] = 0;
	for (int t = 0; t < 32; ++t)
		if (t != 1 && t != 4)
			x.tss[1][t] = y.tss[1][t] = 0;
	return d3d8_state_diff(&x, &y, what, n);
}
static void (*g_trace)(uint32_t, uint32_t, uint32_t);
void d3d8_set_draw_trace(void (*fn)(uint32_t, uint32_t, uint32_t))
{
	g_trace = fn;
}
static uint32_t g_heap_at = HEAP;
uint32_t gheap_alloc(uint32_t size, int zero)
{
	uint32_t a = g_heap_at;

	g_heap_at += (size + 15) & ~15u;
	if (zero)
		memset(rt_guest_base + a, 0, size);
	return a;
}

/*
 * the game's texture lookup (f_1003af10) and the windowed factor (f_1000be50:
 * each channel's below 0.8 scaled, at most 1)
 */
static uint32_t g_finds, g_windowed, g_double = 1, g_double_asked;
/*
 * the silhouette pass's Begin and End (f_10033800, f_10033a70), as the test
 * models them: Begin answers 0 unless the gate is open (the shadow mode 1, the
 * distance under the far one, the model's target), else the target cleared the
 * first time (model+0x48+4), the textures and the factor it is given kept, the
 * state of the pass set (the factor, stage 0 the factor alone, no lighting, fog
 * or z, flat; stage 1 off); End puts back what Begin touched but the factor and
 * the textures, which it sets from what Begin was given, and stage 1 by the env
 * mode it is given
 */
static struct Sim g_sil_saved;
static uint32_t g_sil_tf, g_sil_tex[2], g_sil_begin_n, g_sil_end_n,
	g_sil_clears, g_sil_bad_args, g_sil_in, g_sil_bug;
static uint32_t sil_iface(uint32_t t)
{
	return t ? (rd32(t + 0x40) ? rd32(t + 0x40) : rd32(t + 0x44)) : 0;
}
static uint32_t sil_begin(uint32_t self, const uint32_t *args)
{
	if (rd16(FFXI_SCENE_SHADOW_MODE) != 1 ||
	    !(rdf32(FFXI_CHARS_B_SHADOW_DIST) <
	      rdf32(FFXI_CHARS_B_SHADOW_FAR)) ||
	    !rd32(self + 8))
		return 0;
	++g_sil_begin_n;
	if (!rd8(self + 4)) {
		wr8(self + 4, 1);
		++g_sil_clears;
	}
	g_sil_bad_args += args[0] != FFXI_CHARS_B_TEX0;
	g_sil_tex[0] = rd32(args[0]), g_sil_tex[1] = rd32(args[0] + 4),
	g_sil_tf = args[1];
	g_sil_saved = g_sim;
	g_sim.rs[60] = 0x80ffffffu, g_sim.rs[7] = 0, g_sim.rs[14] = 0,
	g_sim.rs[9] = 1, g_sim.rs[28] = 0, g_sim.rs[137] = 0;
	g_sim.tss[0][1] = 3, g_sim.tss[0][3] = 3, g_sim.tss[0][4] = 3,
	g_sim.tss[0][6] = 3, g_sim.tss[1][1] = 1, g_sim.tss[1][4] = 1;
	g_sil_in = 1;
	return 1;
}
static void sil_end(const uint32_t *args)
{
	++g_sil_end_n;
	g_sil_in = 0;
	const struct Sim *o = &g_sil_saved;

	g_sim.rs[7] = o->rs[7], g_sim.rs[14] = o->rs[14],
	g_sim.rs[9] = o->rs[9], g_sim.rs[28] = o->rs[28],
	g_sim.rs[137] = o->rs[137];
	for (int t = 1; t <= 6; ++t)
		g_sim.tss[0][t] = o->tss[0][t];
	g_sim.rs[60] = g_sil_tf;
	g_sim.tex[0] = sil_iface(g_sil_tex[0]);
	g_sim.tex[1] = sil_iface(g_sil_tex[1]);
	static const uint32_t PLAIN[6] = { 5, 3, 6, 3, 0, 0 },
			      ENVV[6] = { 0x12, 2, 7, 2, 3, 0 };
	static const uint32_t IDX[6] = { 1, 3, 4, 6, 0x18, 0xb };
	const uint32_t env = args[0];

	for (int k = 0; k < 6; ++k)
		g_sim.tss[1][IDX[k]] =
			env && env <= 2 ?
				(k == 5 ? (env == 2 ? 0x10001u : 0x30001u) :
					  ENVV[k]) :
				PLAIN[k];
}
static const float WF[3] = { 1.25f, 1.5f, 3.0f };
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned int nargs,
			const uint32_t *args)
{
	(void)nargs;
	if (fn == FFXI_SCENE_TEX_FIND) {
		++g_finds;
		char name[17];

		for (int k = 0; k < 16; ++k)
			name[k] = (char)rd8(args[0] + (uint32_t)k);
		name[16] = 0;
		return !strcmp(name, "tex_a") ? TEXOBJ_A :
		       !strcmp(name, "tex_b") ? TEXOBJ_B :
						0;
	}
	if (fn == FFXI_CHARS_B_DOUBLE)
		return ++g_double_asked, g_double;
	if (fn == FFXI_CHARS_B_SIL_BEGIN)
		return sil_begin(self, args);
	if (fn == FFXI_CHARS_B_SIL_END)
		return sil_end(args), 1u;
	if (fn == FFXI_SCENE_LIGHT_FACTOR) {
		uint32_t l = args[0];

		if (!g_windowed)
			return 0;
		for (int c = 0; c < 3; ++c)
			if (!(rdf32(l + 4 + 4 * (uint32_t)c) < 0.8f))
				return 0;
		for (int c = 0; c < 3; ++c) {
			float p = WF[c] * rdf32(l + 4 + 4 * (uint32_t)c);

			wrf32(l + 4 + 4 * (uint32_t)c, p < 1.0f ? p : 1.0f);
		}
		return 1;
	}
	return 0;
}

/*
 * the model of f_1002dc10
 */
struct RecDraw {
	/* sil: a draw of the silhouette pass (Begin to End) */
	uint32_t prim, start, count, pass, sil;
	struct Sim st;
};
static struct RecDraw g_ra[512], g_rb[512];
static int g_nra, g_nrb;
/* the resource it walks (the wrap resolves it from the mesh) */
static uint32_t g_model_res;
/* (a mutation: the model's AMBIENT a byte off, for the B dry check to find) */
static int g_model_bug;
/* the passes' gates the model found open (not drawn here) */
static uint32_t g_model_passes;

/* f_1002f130, f_1002f160 */
static void m_stream(uint32_t s, uint32_t vb, uint32_t stride)
{
	wr32(FFXI_CHARS_B_STREAMS + 4 * s, vb);
	wr32(FFXI_CHARS_B_STRIDES + 4 * s, stride);
	if (vb)
		d3d8_host_stream(s, vb, stride);
}
static void m_dip(uint32_t prim, uint32_t start, uint32_t n)
{
	if (g_trace)
		g_trace(prim, start, n);
	if (g_tag && g_nra < 512) {
		struct RecDraw *r = &g_ra[g_nra++];

		r->prim = prim, r->start = start, r->count = n,
		r->sil = g_sil_in;
		r->pass = g_sim.stream[0] == g_tag->vb[0] ? 0u :
			  g_sim.stream[0] == g_tag->vb[1] ? 1u :
							    9u;
		r->st = g_sim;
	}
}
static void m_setlight(uint32_t dev, uint32_t k, uint32_t lp) /* f_1000bf30 */
{
	uint32_t type = rd32(lp);

	if (type == 1) {
		/* (fcomp 0.0; test ah,5; jp: below 0 alone) */
		if (rdf32(lp + 0x4c) < 0.0f || rdf32(lp + 0x5c) < 0.0f)
			return;
	} else if (type == 3) {
		if (rdf32(lp + 0x40) == 0.0f && rdf32(lp + 0x44) == 0.0f &&
		    rdf32(lp + 0x48) == 0.0f)
			return;
	} else
		return;
	for (uint32_t w = 0; w < 26; ++w)
		wr32(M_COPY + 4 * w, rd32(lp + 4 * w));
	uint32_t from = (guest_thiscall(FFXI_SCENE_LIGHT_FACTOR, dev, 1,
					(uint32_t[]){ M_COPY }) &
			 0xff) == 1 ?
				M_COPY :
				lp;
	uint32_t w[26];

	for (uint32_t i = 0; i < 26; ++i)
		w[i] = rd32(from + 4 * i);
	d3d8_host_light(k, w);
}
/* (the values here are in range) */
static uint32_t m_ftol(float x)
{
	return (uint32_t)(int64_t)x;
}

static void model_da20(Guest *g)
{
	const uint32_t res = g_model_res, model = rt_arg(g, 1),
		       a5 = rt_arg(g, 4), a6 = rt_arg(g, 5);
	const uint32_t dev = rd32(FFXI_SCENE_DEV);

	wr32(FFXI_CHARS_B_VS, 0); /* f_1002f1c0(0) */
	wr32(FFXI_CHARS_B_SKIN_PALETTE, rd32(FFXI_SCENE_PALETTE));
	const uint8_t envcfg = rd8(dev + 0x921);

	wr32(a5, 0);
	wr32(a6, 0);
	wr16(FFXI_CHARS_B_SKIN_COUNTS, rd16(rd32(res + 0x42)));
	wr16(FFXI_CHARS_B_SKIN_COUNTS + 2, rd16(rd32(res + 0x42) + 2));
	wr32(FFXI_CHARS_B_SKIN_DESC, rd32(res + 0x48));
	wr32(FFXI_CHARS_B_SKIN_WEIGHTED,
	     rd32(res + 0x48) + 4 * rd16(rd32(res + 0x42)));
	const uint32_t vbuf = rd32(res + 0x5e);

	if (!rd32(vbuf + 0x40) || !rd32(vbuf + 0x4c))
		return;
	if (rd8(FFXI_SCENE_SKIN_FORCE) || rd8(model + 0xb8) != 1) {
		if (!rd32(vbuf + 0x44) || !rd32(vbuf + 0x48))
			return;
		if ((rd8(res + 0x34) & 1) &&
		    (!rd32(vbuf + 0x50) || !rd32(vbuf + 0x54)))
			return;
		wr8(model + 0xb8, 1); /* (f_1002f1d0 skins: not modelled) */
	}
	/*
	 * ebx: the texture factor of 0x80808080 and the tint, 1002de5c's
	 * arithmetic
	 */
	uint32_t C = rd32(FFXI_CHARS_B_COLOR), T = rd32(FFXI_SCENE_TINT);
	uint32_t ebx = ((((C >> 7) & ~1u) * (T >> 8)) & 0xff00u) |
		       ((((C >> 16) * (T >> 16)) & 0x7f80u) << 9) |
		       0x80000000u | (((C * T) >> 7) & 0xffu);
	d3d8_host_rs(0x3c, ebx);
	d3d8_host_texture(0, 0);
	wr32(FFXI_CHARS_B_TEX0, 0);
	wr32(FFXI_CHARS_B_TEX1, 0);
	d3d8_host_tss(0, 2, 0), d3d8_host_tss(0, 5, 0), d3d8_host_tss(1, 1, 5),
		d3d8_host_tss(1, 3, 3), d3d8_host_tss(1, 4, 6);
	d3d8_host_tss(1, 6, 3), d3d8_host_tss(1, 0x18, 0),
		d3d8_host_tss(1, 0xb, 0);
	switch (rd8(res + 0x33)) {
	case 2:
		wr8(model + 0xa9, 1);
		break;
	case 3:
		wr8(model + 0xa9, 1), wr8(model + 0xaa, 1);
		break;
	case 4:
		wr8(model + 0xa9, 1), wr8(model + 0xaa, 1),
			wr8(model + 0xab, 1);
		break;
	case 5:
		wr8(model + 0xa9, 1), wr8(model + 0xaa, 1),
			wr8(model + 0xab, 1), wr8(model + 0xb0, 1),
			wr8(model + 0xac, 1);
		break;
	case 6:
		wr8(model + 0xa9, 1), wr8(model + 0xaa, 1),
			wr8(model + 0xab, 1), wr8(model + 0xb0, 1);
		break;
	case 0x12:
		wr8(model + 0xad, 1);
		break;
	case 0x22:
		wr8(model + 0xaf, 1);
		break;
	case 0x32:
		wr8(model + 0xae, 1);
		break;
	default:
		break;
	}
	uint32_t p = rd32(res + 0x36), e = 0, envmode = 0;
	uint8_t hidden = 0;

	for (; 1;) {
		uint16_t op = rd16(p);

		if (op == 0xffff)
			break;
		if (op & 0x8000) {
			uint32_t k = (op >> 4) & 15;

			if (k == 0) {
				d3d8_host_tss(0, 2, 2);
				d3d8_host_tss(0, 5, 2);
				if (!(rd8(p) & 1)) {
					uint32_t o = guest_thiscall(
						FFXI_SCENE_TEX_FIND,
						rd32(FFXI_SCENE_TEX_MGR), 2,
						(uint32_t[]){ p + 2, res });
					wr8(p, rd8(p) | 1);
					wr32(p + 2, o);
				}
				uint32_t o = rd32(p + 2);

				if (o && o != rd32(FFXI_CHARS_B_TEX0)) {
					wr32(FFXI_CHARS_B_TEX0, o);
					d3d8_host_texture(
						0, rd32(o + 0x40) ?
							   rd32(o + 0x40) :
							   rd32(o + 0x44));
				}
				p += 0x12;
				continue;
			}
			if (k != 1)
				return; /* (the game would loop here) */
			uint8_t rec[0x2c];

			for (int i = 0; i < 0x2c; ++i)
				rec[i] = rd8(p + 2 + (uint32_t)i);
			uint32_t r = p + 2;
			uint32_t cls = (rd32(r + 0xc) >> 8) & 0xf;

			if (rd8(vbuf + 0x69) && rd16(r + 0x1c))
				cls = 8;
			envmode = 0;
			hidden = rd8(model + 0xa8 + cls) != 0;
			float f = rdf32(r + 0x10);

			for (uint32_t L = FFXI_SCENE_ACTOR_LIGHTS, k2 = 0;
			     k2 < 4; L += 0x68, ++k2) {
				if (!rd32(L))
					continue;
				for (uint32_t w = 0; w < 26; ++w)
					wr32(FFXI_CHARS_B_LIGHT_COPY + 4 * w,
					     rd32(L + 4 * w));
				for (uint32_t c = 0; c < 3; ++c) {
					const uint32_t at =
						FFXI_CHARS_B_LIGHT_COPY + 4 +
						4 * c;

					wrf32(at, f * rdf32(at));
				}
				m_setlight(dev, k2, FFXI_CHARS_B_LIGHT_COPY);
			}
			uint32_t bytes[4];

			for (uint32_t c = 0; c < 3; ++c) {
				const double amb =
					rd8(FFXI_SCENE_ACTOR_AMBIENT + c);
				uint32_t v =
					(uint32_t)(int64_t)(amb * (double)f);
				bytes[c] = v > 0xff ? 0xff : v;
			}
			bytes[3] = rd8(FFXI_SCENE_ACTOR_AMBIENT + 3);
			d3d8_host_rs(0x8b, (bytes[0] | bytes[1] << 8 |
					    bytes[2] << 16 | bytes[3] << 24) +
						   (uint32_t)g_model_bug);
			uint32_t env = rd32(FFXI_SCENE_ENV_TEX);

			if (rd16(r + 0xe) && env && rd32(env) && envcfg == 1) {
				envmode = 2;
				ebx = (ebx & 0xffffff) |
				      m_ftol(rdf32(r + 0x24) *
					     rdf32(FFXI_CHARS_B_HALF))
					      << 24;
				d3d8_host_rs(0x3c, ebx);
				d3d8_host_tss(1, 1, 0x12),
					d3d8_host_tss(1, 3, 2),
					d3d8_host_tss(1, 4, 7),
					d3d8_host_tss(1, 6, 2);
				uint32_t xf[16];

				for (int w = 0; w < 16; ++w)
					xf[w] = rd32(FFXI_CHARS_B_ENV_XF +
						     4 * (uint32_t)w);
				d3d8_host_transform(0x11, xf);
				d3d8_host_tss(1, 0x18, 3);
				d3d8_host_tss(1, 0xb, 0x10001);
				wr32(FFXI_CHARS_B_TEX1, 0);
				uint32_t t = rd32(rd32(env) + 0x30);

				if (t) {
					wr32(FFXI_CHARS_B_TEX1, t);
					d3d8_host_texture(
						1, rd32(t + 0x40) ?
							   rd32(t + 0x40) :
							   rd32(t + 0x44));
				}
			} else if (rdf32(r + 0x28) != 0.0f && envcfg == 1) {
				envmode = 1;
				ebx = (ebx & 0xffffff) |
				      m_ftol(rdf32(r + 0x24) *
					     rdf32(FFXI_CHARS_B_HALF))
					      << 24;
				d3d8_host_rs(0x3c, ebx);
				d3d8_host_tss(1, 1, 0x12),
					d3d8_host_tss(1, 3, 2),
					d3d8_host_tss(1, 4, 7),
					d3d8_host_tss(1, 6, 2);
				uint32_t xf[16];

				for (int w = 0; w < 16; ++w)
					xf[w] = rd32(FFXI_CHARS_B_REFLECT_XF +
						     4 * (uint32_t)w);
				d3d8_host_transform(0x11, xf);
				d3d8_host_tss(1, 0x18, 3);
				d3d8_host_tss(1, 0xb, 0x30001);
				uint32_t t = rd32(FFXI_CHARS_B_REFLECT_TEX);

				wr32(FFXI_CHARS_B_TEX1, t);
				d3d8_host_texture(1, rd32(t + 0x40) ?
							     rd32(t + 0x40) :
							     rd32(t + 0x44));
			} else {
				d3d8_host_tss(1, 1, 5), d3d8_host_tss(1, 3, 3),
					d3d8_host_tss(1, 4, 6),
					d3d8_host_tss(1, 6, 3);
				d3d8_host_tss(1, 0x18, 0);
				d3d8_host_tss(1, 0xb, 0);
				uint32_t c = rd32(r), t = rd32(FFXI_SCENE_TINT);

				ebx = ((((c >> 7) & ~1u) * (t >> 8)) &
				       0xff00u) |
				      ((((c >> 7) & 0xfffffe00u) * (t >> 16)) &
				       0xff0000u) |
				      (((c * t) >> 7) & 0xffu) | 0x80000000u;
				d3d8_host_rs(0x3c, ebx);
			}
			(void)rec;
			(void)envmode;
			p += 0x2e;
			continue;
		}
		uint32_t n = rd16(p + 2);

		if (op == 0x43 || op == 0x4353) {
			p += op == 0x43 ? 4 + 10 * n : 0xc + 2 * n;
			continue;
		}
		if (op != 0x54 && op != 0x5453)
			return; /* (the game would loop) */
		uint32_t prim = op == 0x54 ? 4 : 5,
			 cnt = op == 0x54 ? 3 * n : n + 2;
		if (rd8(vbuf + 0x68) && !hidden) {
			uint32_t vs = rd32(vbuf + 0x64);

			wr32(FFXI_CHARS_B_VS, vs);
			if (vs)
				d3d8_host_vs(vs);
			m_stream(0, rd32(vbuf + 0x44), 12),
				m_stream(1, rd32(vbuf + 0x48), 12),
				m_stream(2, rd32(vbuf + 0x4c), 8);
			m_stream(3, 0, 0);
			d3d8_host_indices(rd32(vbuf + 0x40), 0);
			m_dip(prim, e, n);
			wr32(FFXI_CHARS_B_PRIMS, rd32(FFXI_CHARS_B_PRIMS) + n);
			wr32(FFXI_CHARS_B_DRAWS, rd32(FFXI_CHARS_B_DRAWS) + 1);
			if (rd8(res + 0x34) & 1) {
				m_stream(0, rd32(vbuf + 0x50), 12);
				m_stream(1, rd32(vbuf + 0x54), 12);
				m_dip(prim, e, n);
				wr32(FFXI_CHARS_B_PRIMS,
				     rd32(FFXI_CHARS_B_PRIMS) + n);
				wr32(FFXI_CHARS_B_DRAWS,
				     rd32(FFXI_CHARS_B_DRAWS) + 1);
			}
		}
		if (!hidden) {
			if (rd8(FFXI_SCENE_SHINE) &&
			    rd32(FFXI_CHARS_B_SHINE_TEX))
				++g_model_passes;
			if (rd8(FFXI_CHARS_B_PROJECT))
				++g_model_passes;
			if (rd16(FFXI_SCENE_SHADOW_MODE) == 1 &&
			    rdf32(FFXI_CHARS_B_SHADOW_DIST) < 4.0f &&
			    rd32(model + 0x48 + 8)) {
				++g_model_passes;
				/*
				 * the silhouette (f_10033800 to f_10033a70)
				 * after the op's draws: the streams again, the
				 * DIP, the mirror's
				 */
				if (rd8(vbuf + 0x68) &&
				    (guest_thiscall(
					     FFXI_CHARS_B_SIL_BEGIN,
					     model + 0x48, 2,
					     (uint32_t[]){ FFXI_CHARS_B_TEX0,
							   ebx ^ g_sil_bug }) &
				     0xff)) {
					uint32_t vs = rd32(vbuf + 0x64);

					if (vs)
						d3d8_host_vs(vs);
					m_stream(0, rd32(vbuf + 0x44), 12),
						m_stream(1, rd32(vbuf + 0x48),
							 12),
						m_stream(2, rd32(vbuf + 0x4c),
							 8);
					m_stream(3, 0, 0);
					d3d8_host_indices(rd32(vbuf + 0x40), 0);
					m_dip(prim, e, n);
					wr32(FFXI_CHARS_B_DRAWS,
					     rd32(FFXI_CHARS_B_DRAWS) + 1);
					if (rd8(res + 0x34) & 1) {
						m_stream(0, rd32(vbuf + 0x50),
							 12);
						m_stream(1, rd32(vbuf + 0x54),
							 12);
						m_dip(prim, e, n);
						wr32(FFXI_CHARS_B_DRAWS,
						     rd32(FFXI_CHARS_B_DRAWS) +
							     1);
					}
					guest_thiscall(FFXI_CHARS_B_SIL_END,
						       model + 0x48, 1,
						       (uint32_t[]){ envmode });
				}
			}
		}
		if (prim == 4)
			wr32(a5, rd32(a5) + cnt);
		else
			wr32(a6, rd32(a6) + cnt);
		e += cnt;
		p += op == 0x54 ? 4 + 30 * n : 0x18 + 10 * n;
	}
}

/*
 * the walk's groups, each draw of each half recorded with the device's state at
 * the group (its streams 0 and 1 the half's, as the game's draw of it had them)
 */
static int g_groups, g_groups_bad, g_group_interleave;
static char
	g_group_resend[64]; /* each group's struct GfxNative.resend, '0'/'1' */
static WlD3d8Device *g_pk_dev;
static int pk_group(const struct GfxNative *gr, uint32_t draws, uint32_t verts);
int d3d8_native_group(const struct GfxNative *gr, uint32_t draws,
		      uint32_t verts)
{
	if (g_pk_dev)
		return pk_group(gr, draws, verts);
	if (g_groups < (int)sizeof(g_group_resend) - 1)
		g_group_resend[g_groups] = gr->resend ? '1' : '0',
		g_group_resend[g_groups + 1] = 0;
	++g_groups;
	static float rp[2][TOTAL][3], rn[2][TOTAL][3];

	ref_skin(0, rp[0], rn[0]);
	ref_skin(1, rp[1], rn[1]);
	uint32_t want_draws = 0, want_verts = 0;

	for (uint32_t i = 0; i < gr->nops; ++i) {
		const struct GfxNativeOp *o = &gr->ops[i];
		uint32_t lo = 0xffffffffu, hi = 0;

		for (uint32_t k = 0; k < o->count; ++k) {
			uint32_t v = gr->idx[o->first + k];

			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
			g_groups_bad += v != g_idx[o->first + k];
		}
		/* (an op of no primitives left out by the walk) */
		g_groups_bad += lo != o->lo || hi != o->hi || !o->count;
		for (uint32_t h = 0; h < (gr->half ? 2u : 1u); ++h) {
			const struct GfxNative *x = h ? gr->half : gr;

			for (int v = 0; v < TOTAL; ++v)
				for (int c = 0; c < 3; ++c)
					g_groups_bad +=
						fword(x->pos[3 * v + c]) !=
							rp[h][v][c] ||
						fword(x->nrm[3 * v + c]) !=
							rn[h][v][c];
			if (g_nrb < 512) {
				struct RecDraw *r = &g_rb[g_nrb++];

				r->prim = o->prim, r->start = o->first,
				r->count = o->prim == 4 ? o->count / 3 :
							  o->count - 2,
				r->pass = h;
				r->sil = g_sil_in;
				r->st = g_sim;
				r->st.stream[0] = h ? VB_MPOS : VB_POS,
				r->st.stream[1] = h ? VB_MNRM : VB_NRM;
			}
			++want_draws;
			want_verts += o->count;
		}
	}
	g_groups_bad += draws != want_draws || verts != want_verts ||
			!gr->half || gr->tex != gr->half->tex || !gr->list;
	g_group_interleave += gr->interleave;
	return 1;
}

/*
 * the walk's hook (d3d8.c's d3d8_chars_group, stood in for): each
 * group given its segment's ways' slot (a void* in the mesh's program, the same
 * for a segment frame to frame), made here at its first group as d3d8.c makes
 * it and freed with the program (gxchars_core.c's gxc_prog_free); the group the
 * whole path's as before
 */
static int g_chars_calls, g_chars_bad, g_ways_made;
int d3d8_chars_group(const struct GfxNative *gr, uint32_t draws, uint32_t verts,
		     void **ways)
{
	++g_chars_calls;
	g_chars_bad += ways == NULL;
	if (ways && !*ways)
		*ways = calloc(1, 64), ++g_ways_made;
	return d3d8_native_group(gr, draws, verts);
}

static int rec_cmp(const void *a, const void *b)
{
	const struct RecDraw *x = (const struct RecDraw *)a,
			     *y = (const struct RecDraw *)b;
	return x->sil != y->sil	    ? (x->sil < y->sil ? -1 : 1) :
	       x->start != y->start ? (x->start < y->start ? -1 : 1) :
	       x->pass != y->pass   ? (x->pass < y->pass ? -1 : 1) :
				      0;
}

static void put_name(uint32_t at, const char *s)
{
	for (int k = 0; k < 16; ++k)
		wr8(at + (uint32_t)k, k < (int)strlen(s) ? (uint8_t)s[k] : 0);
}
static uint32_t s_mat(uint32_t p, uint32_t colour, uint32_t cls, float f,
		      uint16_t env, float env_alpha, float reflect, uint16_t c8)
{
	wr16(p, 0x8010);
	for (uint32_t k = 2; k < 0x2e; ++k)
		wr8(p + k, 0);
	wr32(p + 2, colour), wr32(p + 2 + 0xc, cls << 8 | 0x3),
		wr16(p + 2 + 0xe, env), wrf32(p + 2 + 0x10, f);
	wr16(p + 2 + 0x1c, c8), wrf32(p + 2 + 0x24, env_alpha),
		wrf32(p + 2 + 0x28, reflect);
	return p + 0x2e;
}
static uint32_t s_tex(uint32_t p, const char *name)
{
	wr16(p, 0x8000);
	put_name(p + 2, name);
	return p + 0x12;
}
static uint32_t s_draw(uint32_t p, uint16_t op, uint32_t n)
{
	wr16(p, op);
	wr16(p + 2, (uint16_t)n);
	uint32_t len = op == 0x54   ? 4 + 30 * n :
		       op == 0x5453 ? 0x18 + 10 * n :
		       op == 0x43   ? 4 + 10 * n :
				      0xc + 2 * n;
	for (uint32_t k = 4; k < len; ++k)
		wr8(p + k, (uint8_t)(k * 7));
	return p + len;
}

/*
 * the guest's state both ways start from: the stream (records of every kind,
 * hidden and class-8 materials, both environment maps, a texture not found, an
 * untextured first draw, skipped ops, both primitives), the actor's lights
 * (directional, point, none, spot), its ambient, tint, the textures, the device
 */
/*
 * (the last op's count (a skip): 2 to change a count, the ops where they were)
 */
static uint32_t g_last_n = 3;
static uint8_t g_envcfg = 1; /* (dev+0x921: 0, no environment maps) */
/* (light 1's range: 0 taken by f_1000bf30, below 0 refused) */
static float g_point_range = 10.0f;
static void b_guest(void)
{
	glue_guest();
	wr32(RES + 0x36, STREAM);
	wr8(RES + 0x33, 0x12); /* (hides class 5) */
	wr8(VBUF + 0x69, 1);
	wr32(VBUF + 0x64, VSH);
	uint32_t p = STREAM;
	/* an untextured draw before any record */
	p = s_draw(p, 0x54, 9);
	p = s_tex(p, "tex_a");
	p = s_mat(p, 0x80706050u, 1, 1.1f, 0, 0, 0, 0);
	/* (a skipped op inside a segment) */
	p = s_draw(p, 0x54, 27), p = s_draw(p, 0x43, 2),
	p = s_draw(p, 0x54, 18);
	/*
	 * (a draw of no primitives: the game's DIP draws nothing, the segment's
	 * others drawn)
	 */
	p = s_draw(p, 0x54, 0);
	/* hidden (class 5) */
	p = s_mat(p, 0x80808080u, 5, 1.0f, 0, 0, 0, 0);
	p = s_draw(p, 0x54, 27);
	p = s_tex(p, "tex_b");
	/* the reflection's map */
	p = s_mat(p, 0x80604020u, 0, 0.9f, 0, 200.0f, 0.5f, 0);
	p = s_draw(p, 0x54, 27);
	/* not found: tex_b stays */
	p = s_tex(p, "nothing");
	p = s_draw(p, 0x54, 18);
	/* the environment's map; class 8 (not 5) */
	p = s_mat(p, 0x80a0b0c0u, 5, 0.75f, 1, 90.0f, 0, 1);
	p = s_draw(p, 0x54, 36);
	p = s_mat(p, 0x80ffffffu, 0, 0.5f, 0, 0, 0, 0);
	p = s_draw(p, 0x5453, STRIP_INDICES - 2);
	p = s_draw(p, 0x4353, g_last_n);
	wr16(p, 0xffff);
	if (g_last_n < 3)
		/*
		 * (the end where it was too: only the count tells the streams
		 * apart)
		 */
		wr16(p + 2 * (3 - g_last_n), 0xffff);
	/*
	 * (the lists take LIST_INDICES: 9 + 27 + 18 + 27 + 27 + 18 + 36 = 162
	 * triangles)
	 */
	wr32(FFXI_SCENE_DEV, DEV), wr8(DEV + 0x921, g_envcfg),
		wr8(DEV + 0x828, 0);
	wr32(FFXI_SCENE_TINT, 0x80706080u);
	wr32(FFXI_CHARS_B_COLOR, 0x80808080u), wrf32(FFXI_CHARS_B_HALF, 0.5f),
		wrf32(FFXI_CHARS_B_SHADOW_FAR, 4.0f);
	wrf32(FFXI_CHARS_B_SHADOW_DIST, 2.0f);
	const float L[4][8] = { { 3, 0.7f, 0.6f, 0.5f, 0.3f, -0.2f, 0.9f, 0 },
				{ 1, 0.5f, 0.55f, 0.78f, 0, 0, 0, 10.0f },
				{ 0, 1, 1, 1, 0, 0, 1, 0 },
				{ 2, 1, 1, 1, 0, 0, 1, 5.0f } };
	for (uint32_t k = 0; k < 4; ++k) {
		uint32_t l = FFXI_SCENE_ACTOR_LIGHTS + 0x68 * k;

		wr32(l, (uint32_t)L[k][0]);
		for (uint32_t c = 0; c < 3; ++c)
			wrf32(l + 4 + 4 * c, L[k][1 + c]),
				wrf32(l + 0x24 + 4 * c, 0.1f * (float)(c + 1)),
				wrf32(l + 0x40 + 4 * c, L[k][4 + c]);
		wrf32(l + 0x34, 1.0f),
			wrf32(l + 0x4c, k == 1 ? g_point_range : L[k][7]),
			wrf32(l + 0x54, 1.0f), wrf32(l + 0x5c, 0.25f);
	}
	wr8(FFXI_SCENE_ACTOR_AMBIENT, 0x40),
		wr8(FFXI_SCENE_ACTOR_AMBIENT + 1, 0x80),
		wr8(FFXI_SCENE_ACTOR_AMBIENT + 2, 0xf0);
	wr8(FFXI_SCENE_ACTOR_AMBIENT + 3, 0x7f);
	wr32(FFXI_SCENE_TEX_MGR, TEXMGR);
	wr32(TEXOBJ_A + 0x40, TEX_IF_A), wr32(TEXOBJ_B + 0x44, TEX_IF_B),
		wr32(TEXOBJ_E + 0x40, TEX_IF_E),
		wr32(TEXOBJ_R + 0x40, TEX_IF_R);
	wr32(FFXI_SCENE_ENV_TEX, ENV_P), wr32(ENV_P, ENV_Q),
		wr32(ENV_Q + 0x30, TEXOBJ_E);
	wr32(FFXI_CHARS_B_REFLECT_TEX, TEXOBJ_R);
	for (uint32_t w = 0; w < 16; ++w) {
		wrf32(FFXI_CHARS_B_ENV_XF + 4 * w, 0.5f + (float)w);
		wrf32(FFXI_CHARS_B_REFLECT_XF + 4 * w, -1.0f - (float)w);
	}
	/* the wrap's frame: the model, the outputs */
	wr32(STACK, 0xdeadbeef), wr32(STACK + 8, MODEL),
		wr32(STACK + 20, STACK + 0x40), wr32(STACK + 24, STACK + 0x44);
	wr32(STACK + 0x40, 0x55);
	wr32(STACK + 0x44, 0x66);
	wr32(FFXI_CHARS_B_PRIMS, 1000);
	wr32(FFXI_CHARS_B_DRAWS, 2000);
	memset(&g_sim, 0, sizeof(g_sim));
	for (int i = 0; i < 256; ++i)
		g_sim.rs[i] = 0x1000u +
			      (uint32_t)i; /* (what the meshes before left) */
	/* (no blending: the halves' order free) */
	g_sim.rs[27] = 0;
	/* (depth tested and written, no stencil) */
	g_sim.rs[7] = 1;
	g_sim.rs[14] = 1;
	g_sim.rs[23] = 4;
	g_sim.rs[52] = 0;
	g_sim.light[0][0] = 0x77;
	/* (the mesh before's texture: reset at the mesh's start) */
	g_sim.tex[0] = 0x999;
	wr32(FFXI_CHARS_B_TEX0, TEXOBJ_A);
}

/* the guest's words the draw writes (both ways compared) */
static const uint32_t B_WATCH[][2] = {
	{ FFXI_CHARS_B_VS, 4 },	   { FFXI_CHARS_B_SKIN_PALETTE, 0x14 },
	{ FFXI_CHARS_B_TEX0, 8 },  { FFXI_CHARS_B_STREAMS, 0x20 },
	{ FFXI_CHARS_B_PRIMS, 8 }, { FFXI_CHARS_B_LIGHT_COPY, 0x68 },
	{ MODEL + 0xa8, 0x14 },	   { STACK + 0x40, 8 },
	{ STREAM, 0x1800 }
};
static uint8_t g_watch[2][0x2000];
static void watch(int k)
{
	uint32_t at = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(B_WATCH); ++i)
		for (uint32_t b = 0; b < B_WATCH[i][1]; ++b)
			g_watch[k][at++] = rd8(B_WATCH[i][0] + b);
}

static struct Sim g_end[2];
/* (run once the guest is made: a test's own state) */
static void (*g_pre)(void);
/* per way: Begins, Ends, clears, Begin's arguments wrong */
static uint32_t g_sil_n[2][4];
static int one_way(int stage, Guest *g, int windowed)
{
	b_guest();
	if (g_pre)
		g_pre();
	g_sil_begin_n = g_sil_end_n = g_sil_clears = g_sil_bad_args = g_sil_in =
		0;
	g_windowed = (uint32_t)windowed;
	memset(g, 0, sizeof(*g));
	g->esp = STACK;
	g_nra = g_nrb = 0, g_groups = g_groups_bad = g_group_interleave = 0,
	g_model_passes = 0;
	g_chars_calls = g_chars_bad = 0;
	g_group_resend[0] = 0;
	g_model_on = 1;
	g_model_res = RES;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	int r = gxchars_mesh_draw(g, RES, MODEL, PAL, NB);

	g_model_on = 0;
	g_end[stage] = g_sim;
	g_sil_n[stage][0] = g_sil_begin_n, g_sil_n[stage][1] = g_sil_end_n,
	g_sil_n[stage][2] = g_sil_clears;
	g_sil_n[stage][3] = g_sil_bad_args;
	watch(stage);
	return r;
}

static void test_stage_b(void)
{
	Guest g;

	g_log[0] = 0;
	setenv("FFXI_GX_CHARS_LOG", "1", 1);
	static const char *const VARIANT[3] = {
		"", " (the windowed factor, a point light of range 0)",
		" (dev+0x921 0)"
	};
	for (int variant = 0; variant < 3; ++variant) {
		const int windowed = variant == 1;

		g_point_range = variant == 1 ? 0.0f : 10.0f,
		g_envcfg = variant == 2 ? 0 : 1;
		/* stage A: the model drawn with stage A's tag */
		setenv("FFXI_GX_CHARS", "1", 1);
		gxchars_setup(1);
		next_frame();
		int ra = one_way(0, &g, windowed);
		int na = 0;

		for (int i = 0; i < g_nra; ++i)
			if (g_ra[i].count)
				/*
				 * (the game's draws of no primitives draw
				 * nothing: the walk leaves them out)
				 */
				g_ra[na++] = g_ra[i];
		check(ra == 1 && na > 0 && g.esp == STACK + 4 + 0x18,
		      "stage A: the model's draws recorded, it returned");
		int pass_ok = 1;

		for (int i = 0; i < na; ++i)
			pass_ok &= g_ra[i].pass < 2;
		check(pass_ok,
		      "stage A: each of the model's draws one of the tag's passes");
		/* stage B: the walk */
		setenv("FFXI_GX_CHARS", "2", 1);
		gxchars_setup(1);
		next_frame();
		int rb = one_way(1, &g, windowed);

		check(rb == 1 && g.esp == STACK + 4 + 0x18,
		      "stage B: walked here, the wrap returned (ret 0x18)");
		check(g_groups > 0 && g_groups_bad == 0,
		      "stage B: the groups' indices, ranges, arrays (the skin, both halves, to the bit), counts");
		check(g_chars_calls == g_groups && g_chars_bad == 0 &&
			      g_ways_made > 0,
		      "stage B (P3): every group given to the runtime's hook with its segment's ways' slot, the ways made at the first group");
		{
			/*
			 * struct GfxNative.resend, charsresend's mark: the
			 * walk's first group (before any record), then the
			 * first after each material record (one after a hidden
			 * material's draws too: the record before it set the
			 * state), not a group after a texture record alone
			 * (tex_b's "nothing")
			 */
			char what2[160];

			snprintf(
				what2, sizeof(what2),
				"stage B: the groups that start new state marked to be sent whole (%s, want 111011)",
				g_group_resend);
			check(!strcmp(g_group_resend, "111011"), what2);
		}
		check(g_nrb == na, "stage B: as many draws as the game's");
		qsort(g_ra, (size_t)na, sizeof(g_ra[0]), rec_cmp);
		qsort(g_rb, (size_t)g_nrb, sizeof(g_rb[0]), rec_cmp);
		int same = g_nrb == na, first_bad = -1;
		char what[200] = "";

		for (int i = 0; same && i < na; ++i) {
			char d[160];

			if (g_ra[i].prim != g_rb[i].prim ||
			    g_ra[i].start != g_rb[i].start ||
			    g_ra[i].count != g_rb[i].count ||
			    g_ra[i].pass != g_rb[i].pass)
				same = 0, first_bad = i,
				snprintf(what, sizeof(what), "draw %d", i);
			else if (d3d8_state_diff(&g_ra[i].st, &g_rb[i].st, d,
						 sizeof(d)))
				same = 0, first_bad = i,
				snprintf(what, sizeof(what),
					 "draw %d (first %u, pass %u): %s", i,
					 g_ra[i].start, g_ra[i].pass, d);
		}
		if (!same)
			printf("stage B%s: the first difference: %s\n",
			       VARIANT[variant], what);
		(void)first_bad;
		char msg[160];

		snprintf(msg, sizeof(msg),
			 "stage B%s: every draw's device state the game's",
			 VARIANT[variant]);
		check(same, msg);
		char d[160];
		int end_diff =
			d3d8_state_diff(&g_end[0], &g_end[1], d, sizeof(d));
		if (end_diff)
			printf("stage B%s: the end's state: %s\n",
			       VARIANT[variant], d);
		check(!end_diff,
		      "stage B: the device's state at the end the game's");
		int guest_same =
			!memcmp(g_watch[0], g_watch[1], sizeof(g_watch[0]));
		if (!guest_same)
			for (unsigned int i = 0, at = 0;
			     i < ARRAY_SIZE(B_WATCH); ++i)
				for (uint32_t b = 0; b < B_WATCH[i][1];
				     ++b, ++at)
					if (g_watch[0][at] != g_watch[1][at]) {
						printf("stage B: the guest's %05x differs: %02x (the game's) %02x\n",
						       B_WATCH[i][0] + b,
						       g_watch[0][at],
						       g_watch[1][at]);
						i = 99;
						break;
					}
		check(guest_same,
		      "stage B: the guest's writes the game's (counters, caches, outputs, hide flags, the stream's resolved textures)");
	}
	g_point_range = 10.0f;
	g_envcfg = 1;
	/*
	 * FFXI_GX_CHARS_LOG=<frame>: the walk logged at that frame alone (its
	 * material and texture records, its groups); =1 (the 2 s line) none
	 */
	check(!strstr(g_log, "[gxchars] mat:") &&
		      !strstr(g_log, "[gxchars] grp:"),
	      "stage B: FFXI_GX_CHARS_LOG=1 logs no walk");
	{
		setenv("FFXI_GX_CHARS", "2", 1);
		setenv("FFXI_GX_CHARS_LOG", "4096", 1);
		gxchars_setup(1);
		int found = 0, after = -1;

		for (int k = 0; k < 6000 && after < 0; ++k) {
			g_log[0] = 0;
			next_frame();
			(void)one_way(1, &g, 0);
			int has = strstr(g_log, "[gxchars] mat:") &&
				  strstr(g_log, "[gxchars] tex:") &&
				  strstr(g_log, "[gxchars] grp:");
			if (found)
				after = has;
			found |= has;
		}
		check(found && after == 0,
		      "stage B: FFXI_GX_CHARS_LOG=<frame> logs the walk's records and groups at that frame alone");
		setenv("FFXI_GX_CHARS_LOG", "1", 1);
		gxchars_setup(1);
		g_log[0] = 0;
	}
	/*
	 * the order: no blending, every op of half 0 then half 1 (interleave
	 * 0); blending on, the game's order
	 */
	check(g_group_interleave == 0,
	      "stage B: opaque groups' halves one after the other");
	/*
	 * left to stage A, each counted: a pass's gate open, the device's
	 * double draw, a stream the compile refuses
	 */
	static const struct {
		uint32_t at, value;
		int width;
		const char *what;
	} LEFT[] = { { FFXI_SCENE_SHINE, 1, 1, "shine" },
		     { FFXI_CHARS_B_PROJECT, 1, 1, "projection" },
		     { FFXI_SCENE_SHADOW_MODE, 1, 2, "silhouette" },
		     { DEV + 0x828, 1, 1, "double draw" } };
	setenv("FFXI_GX_CHARS", "2", 1);
	gxchars_setup(1);
	for (unsigned int k = 0; k < ARRAY_SIZE(LEFT); ++k) {
		b_guest();
		wr32(FFXI_CHARS_B_SHINE_TEX, 0x1234);
		wr32(MODEL + 0x48 + 8, 0x4321);
		if (LEFT[k].width == 1)
			wr8(LEFT[k].at, (uint8_t)LEFT[k].value);
		else
			wr16(LEFT[k].at, (uint16_t)LEFT[k].value);
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		memset(&g_game, 0, sizeof(g_game));
		g_groups = 0, g_model_on = 1, g_model_res = RES,
		g_model_passes = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		int r = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);

		g_model_on = 0;
		char what[120];

		snprintf(
			what, sizeof(what),
			"stage B: %s's gate open: the game's draw, stage A's tag (no groups)",
			LEFT[k].what);
		check(r == 1 && g_game.calls == 1 && g_game.tagged &&
			      g_groups == 0 && (k == 3 || g_model_passes > 0),
		      what);
	}
	/*
	 * device+0x828 set but the game's f_1000ca00 says one draw (another
	 * target): walked here
	 */
	b_guest();
	wr8(DEV + 0x828, 1);
	g_double = 0;
	g_double_asked = 0;
	memset(&g, 0, sizeof(g));
	g.esp = STACK;
	memset(&g_game, 0, sizeof(g_game));
	g_groups = 0;
	g_model_on = 1;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
		      g_game.calls == 0 && g_groups > 0 && g_double_asked == 1,
	      "stage B: device+0x828 with the game's f_1000ca00 saying one draw: walked here");
	g_model_on = 0;
	g_double = 1;
	b_guest();
	/*
	 * (an op the game does not know, where the first material record was)
	 */
	wr16(STREAM + 0x124, 0x77);
	memset(&g, 0, sizeof(g));
	g.esp = STACK;
	memset(&g_game, 0, sizeof(g_game));
	g_groups = 0;
	g_model_on = 1;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
		      g_game.tagged && g_groups == 0,
	      "stage B: a stream the compile refuses: stage A's");
	g_model_on = 0;
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	const char *bl = strstr(g_log, "[gxchars] stage B: ");

	check(bl && strstr(bl, "shine 1") && strstr(bl, "projection 1") &&
		      strstr(bl, "silhouette 1") &&
		      strstr(bl, "double draw 1") && strstr(bl, "op 1"),
	      "stage B: the log's reasons counted");
	/*
	 * a stream refused is tried again GXC_REMARK_FRAMES frames on (here:
	 * the same stream, made right again); blending on at the walk: the
	 * game's order (interleave)
	 */
	for (int k = 0; k < GXC_REMARK_FRAMES; ++k)
		next_frame();
	b_guest();
	g_sim.rs[27] = 1;
	memset(&g, 0, sizeof(g));
	g.esp = STACK;
	g_groups = 0;
	g_group_interleave = 0;
	g_nrb = 0;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 && g_groups > 0 &&
		      g_group_interleave == g_groups,
	      "stage B: a refused stream tried again later; blending on: the groups drawn in the game's order");
	/*
	 * the halves' order shows without blending too: no depth test or write,
	 * ZFUNC ALWAYS, the stencil
	 */
	static const uint32_t ORDER[][2] = {
		{ 7, 0 }, { 14, 0 }, { 23, 8 }, { 52, 1 }
	};
	int order_ok = 1;

	for (unsigned int k = 0; k < ARRAY_SIZE(ORDER); ++k) {
		b_guest();
		g_sim.rs[ORDER[k][0]] = ORDER[k][1];
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		g_groups = 0;
		g_group_interleave = 0;
		g_nrb = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		order_ok &= gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
			    g_groups > 0 && g_group_interleave == g_groups;
	}
	check(order_ok,
	      "stage B: depth test or write off, ZFUNC ALWAYS or the stencil on: the game's order");
	/*
	 * an op's count changed in the stream, every op word where it was: its
	 * program made again (gxc_prog_same reads each op's count)
	 */
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	for (int k = 0; k < 2; ++k) {
		g_last_n = k ? 2 : 3;
		b_guest();
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		g_groups = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		(void)gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
	}
	g_last_n = 3;
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	bl = strstr(g_log, "[gxchars] stage B: ");
	unsigned int made_kb = 0, kept_kb = 0;
	const char *pm = bl ? strstr(bl, "programs made 1, ") : NULL;

	if (pm)
		sscanf(pm, "programs made 1, %u KB, %u KB kept", &made_kb,
		       &kept_kb);
	check(pm && made_kb > 0 && kept_kb == made_kb &&
		      strstr(bl, "2 ops of no primitives left out"),
	      "stage B: an op's count changed: the program made again; the op of no primitives left out; the program's bytes kept counted");
	if (bl && !(strstr(bl, "programs made 1,") &&
		    strstr(bl, "2 ops of no primitives left out")))
		printf("%s", bl);
	/*
	 * the gxcharsb lever: booted as stage A, stage B from the next mesh,
	 * and back
	 */
	setenv("FFXI_GX_CHARS", "1", 1);
	gxchars_setup(1);
	int stage_ok = gxchars_stage_get() == 1 && gxchars_stage(3) < 0;

	for (int k = 0; k < 3; ++k) {
		const int want = k == 1 ? 2 : 1;

		if (k)
			stage_ok &= gxchars_stage(want) == 0 &&
				    gxchars_stage_get() == want;
		b_guest();
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		memset(&g_game, 0, sizeof(g_game));
		g_groups = 0;
		g_model_on = 1;
		g_model_res = RES;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		stage_ok &= gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1;
		g_model_on = 0;
		stage_ok &= want == 2 ? g_groups > 0 && g_game.calls == 0 :
					g_groups == 0 && g_game.calls == 1 &&
						g_game.tagged;
	}
	check(stage_ok,
	      "the gxcharsb lever: stage A booted, B from the next mesh, A again (3 refused)");
	/*
	 * the B dry check: the walk without drawing, then the model, compared;
	 * and a difference found
	 */
	setenv("FFXI_GX_CHARS", "0", 1);
	setenv("FFXI_GX_CHARS_BDRY", "1", 1);
	gxchars_setup(1);
	for (int bug = 0; bug < 2; ++bug) {
		b_guest();
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		g_model_on = 1;
		g_model_bug = bug;
		g_groups = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		uint32_t calls = g_sim_calls;

		check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
			      g_groups == 0 && g_sim_calls > calls,
		      "B dry: the game drew, nothing of ours");
		g_model_on = 0;
		g_model_bug = 0;
		g_now += 3000000000ull;
		g_log[0] = 0;
		next_frame();
		const char *dl = strstr(g_log, "stage B dry: meshes compared ");

		if (!bug)
			check(dl && strstr(dl, "compared 1 (") &&
				      strstr(dl, "different 0"),
			      "B dry: the walk's draws and states the model's");
		else {
			check(dl && strstr(dl, "different 1") &&
				      strstr(dl, "rs[139]"),
			      "B dry: a difference (AMBIENT) found and named");
			if (dl && !strstr(dl, "rs[139]"))
				printf("%s\n", dl);
		}
	}
	/*
	 * every hide value of the jump table (0x1002f0f8): the walk's flags put
	 * back before the game's draw, compared after
	 */
	static const uint8_t HIDE[] = { 0, 2, 3, 4, 5, 6, 0x12, 0x22, 0x32 };
	int hide_ok = 1;

	for (unsigned int k = 0; k < sizeof(HIDE); ++k) {
		b_guest();
		wr8(RES + 0x33, HIDE[k]);
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		g_model_on = 1;
		g_groups = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		(void)gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
		g_model_on = 0;
		g_now += 3000000000ull;
		g_log[0] = 0;
		next_frame();
		const char *dl = strstr(g_log, "stage B dry: meshes compared ");
		int ok = dl && strstr(dl, "compared 1 (") &&
			 strstr(dl, "different 0");
		if (!ok)
			printf("hide 0x%x: %s\n", HIDE[k],
			       dl ? dl : "(no line)");
		hide_ok &= ok;
	}
	check(hide_ok,
	      "B dry: every hide value's flags the model's (the walk's put back before the game's draw)");
	unsetenv("FFXI_GX_CHARS_BDRY"), unsetenv("FFXI_GX_CHARS"),
		unsetenv("FFXI_GX_CHARS_LOG");
	g_windowed = 0;
	write_guest();
}

/*
 * the silhouette pass in stage B: the gate
 * open (the shadow mode 1, the distance under 4, the model's target), the model
 * of f_1002dc10 running the game's pass (Begin and End around each op) as stage
 * A's tag, and stage B's walk making it once at its end (one Begin, one End, a
 * group a segment).
 */
static void sil_gate_open(void)
{
	wr16(FFXI_SCENE_SHADOW_MODE, 1), wrf32(FFXI_CHARS_B_SHADOW_DIST, 2.0f),
		wr32(MODEL + 0x48 + 8, 0x4321), wr32(MODEL + 0x48 + 12, 0x4322);
	wr8(MODEL + 0x48 + 4, 0);
}
static void test_stage_b_sil(void)
{
	Guest g;

	g_log[0] = 0;
	setenv("FFXI_GX_CHARS_LOG", "1", 1);
	check(gxchars_sil_get() == 0, "charssil: off by default");
	g_pre = sil_gate_open;
	static const char *const VARIANT[3] = {
		"", " (the windowed factor, a point light of range 0)",
		" (dev+0x921 0)"
	};
	for (int variant = 0; variant < 3; ++variant) {
		const int windowed = variant == 1;

		g_point_range = variant == 1 ? 0.0f : 10.0f,
		g_envcfg = variant == 2 ? 0 : 1;
		setenv("FFXI_GX_CHARS", "1", 1);
		unsetenv("FFXI_GX_CHARS_SIL");
		gxchars_setup(1);
		next_frame();
		int ra = one_way(0, &g, windowed);

		check(ra == 1 && g_sil_n[0][0] > 1 &&
			      g_sil_n[0][0] == g_sil_n[0][1] &&
			      g_sil_n[0][2] == 1,
		      "charssil: the game's pass, Begin and End around each op (the target cleared once)");
		int na = 0, nsa = 0;

		for (int i = 0; i < g_nra; ++i)
			if (g_ra[i].count) {
				nsa += (int)g_ra[i].sil;
				g_ra[na++] = g_ra[i];
			}
		check(nsa > 0 && nsa < na,
		      "charssil: the game's silhouette draws recorded beside the main ones");
		setenv("FFXI_GX_CHARS", "2", 1);
		setenv("FFXI_GX_CHARS_SIL", "1", 1);
		gxchars_setup(1);
		next_frame();
		memset(&g_game, 0, sizeof(g_game));
		int rb = one_way(1, &g, windowed);

		check(rb == 1 && g.esp == STACK + 4 + 0x18 && g_groups > 0 &&
			      g_groups_bad == 0 && g_game.calls == 0,
		      "charssil: stage B walked the mesh the gate was open on (no stage A)");
		check(g_sil_n[1][0] == 1 && g_sil_n[1][1] == 1 &&
			      g_sil_n[1][2] == 1 && g_sil_n[1][3] == 0,
		      "charssil: one Begin and one End a mesh, the target cleared once, Begin's textures at the guest's globals");
		int nsb = 0;

		for (int i = 0; i < g_nrb; ++i)
			nsb += (int)g_rb[i].sil;
		check(nsb == nsa && g_nrb == na,
		      "charssil: as many silhouette draws and main draws as the game's");
		qsort(g_ra, (size_t)na, sizeof(g_ra[0]), rec_cmp);
		qsort(g_rb, (size_t)g_nrb, sizeof(g_rb[0]), rec_cmp);
		int same = g_nrb == na;
		char what[240] = "";

		for (int i = 0; same && i < na; ++i) {
			char d[100];

			if (g_ra[i].prim != g_rb[i].prim ||
			    g_ra[i].start != g_rb[i].start ||
			    g_ra[i].count != g_rb[i].count ||
			    g_ra[i].pass != g_rb[i].pass ||
			    g_ra[i].sil != g_rb[i].sil)
				same = 0,
				snprintf(what, sizeof(what), "draw %d", i);
			else if ((g_ra[i].sil ? d3d8_state_diff_unlit :
						d3d8_state_diff)(&g_ra[i].st,
								 &g_rb[i].st, d,
								 sizeof(d)))
				same = 0,
				snprintf(
					what, sizeof(what),
					"draw %d (first %u, pass %u, silhouette %u): %s",
					i, g_ra[i].start, g_ra[i].pass,
					g_ra[i].sil, d);
		}
		if (!same)
			printf("charssil%s: the first difference: %s\n",
			       VARIANT[variant], what);
		char msg[160];

		snprintf(
			msg, sizeof(msg),
			"charssil%s: every draw the game's, its state too (the silhouette's but for the textures bound)",
			VARIANT[variant]);
		check(same, msg);
		char d[160];
		int end_diff =
			d3d8_state_diff(&g_end[0], &g_end[1], d, sizeof(d));
		if (end_diff)
			printf("charssil%s: the end's state: %s\n",
			       VARIANT[variant], d);
		check(!end_diff,
		      "charssil: the device's state at the end the game's");
		int guest_same =
			!memcmp(g_watch[0], g_watch[1], sizeof(g_watch[0]));
		if (!guest_same)
			for (unsigned int i = 0, at = 0;
			     i < ARRAY_SIZE(B_WATCH); ++i)
				for (uint32_t b = 0; b < B_WATCH[i][1];
				     ++b, ++at)
					if (g_watch[0][at] != g_watch[1][at]) {
						printf("charssil: the guest's %05x differs: %02x (the game's) %02x\n",
						       B_WATCH[i][0] + b,
						       g_watch[0][at],
						       g_watch[1][at]);
						i = 99;
						break;
					}
		check(guest_same,
		      "charssil: the guest's writes the game's (the draw counter counts the silhouette's draws too)");
	}
	g_point_range = 10.0f;
	g_envcfg = 1;
	/*
	 * the lever off (the default) with the gate open: stage A's, as before
	 */
	setenv("FFXI_GX_CHARS", "2", 1);
	unsetenv("FFXI_GX_CHARS_SIL");
	gxchars_setup(1);
	next_frame();
	b_guest();
	sil_gate_open();
	memset(&g, 0, sizeof(g));
	g.esp = STACK;
	memset(&g_game, 0, sizeof(g_game));
	g_groups = 0;
	g_model_on = 1;
	g_model_res = RES;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
		      g_game.calls == 1 && g_game.tagged && g_groups == 0,
	      "charssil off: the silhouette's gate open leaves the mesh to stage A (b_why 3)");
	g_model_on = 0;
	/* the lever at run time: on, a group made, off again */
	check(gxchars_sil_set(1) == 0 && gxchars_sil_get() == 1,
	      "charssil: set on at run time");
	b_guest();
	sil_gate_open();
	memset(&g, 0, sizeof(g));
	g.esp = STACK;
	memset(&g_game, 0, sizeof(g_game));
	g_groups = 0;
	g_model_on = 1;
	g_model_res = RES;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
		      g_game.calls == 0 && g_groups > 0,
	      "charssil: on at run time, the mesh walked by stage B");
	g_model_on = 0;
	g_now += 3000000000ull;
	g_log[0] = 0;
	next_frame();
	{
		unsigned int sm = 0, sg = 0, so = 0;
		const char *sl = strstr(
			g_log, "[gxchars] silhouette (charssil): meshes ");
		if (sl)
			sscanf(sl,
			       "[gxchars] silhouette (charssil): meshes %u, groups %u (%u ops)",
			       &sm, &sg, &so);
		check(sm >= 1 && sg >= sm && so >= sg,
		      "charssil: the log counts the meshes, groups and ops");
	}
	check(gxchars_sil_set(0) == 0 && gxchars_sil_get() == 0,
	      "charssil: set off at run time");
	/*
	 * gate closed (the mode 0, the distance beyond, no target) with the
	 * lever on: walked as before, no Begin
	 */
	setenv("FFXI_GX_CHARS_SIL", "1", 1);
	gxchars_setup(1);
	for (int k = 0; k < 3; ++k) {
		b_guest();
		sil_gate_open();
		if (k == 0)
			wr16(FFXI_SCENE_SHADOW_MODE, 0);
		else if (k == 1)
			wrf32(FFXI_CHARS_B_SHADOW_DIST, 5.0f);
		else
			wr32(MODEL + 0x48 + 8, 0);
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		memset(&g_game, 0, sizeof(g_game));
		g_groups = 0, g_model_on = 1, g_model_res = RES,
		g_sil_begin_n = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
			      g_game.calls == 0 && g_groups > 0 &&
			      g_sil_begin_n == 0,
		      "charssil on, the gate closed: walked as before, no silhouette");
		g_model_on = 0;
	}
	/*
	 * the B dry check with the pass: the walk an op at a time and at the
	 * end, against the model's, and a difference found
	 */
	setenv("FFXI_GX_CHARS", "0", 1), setenv("FFXI_GX_CHARS_BDRY", "1", 1),
		setenv("FFXI_GX_CHARS_SIL", "1", 1);
	gxchars_setup(1);
	for (int bug = 0; bug < 2; ++bug) {
		b_guest();
		sil_gate_open();
		memset(&g, 0, sizeof(g));
		g.esp = STACK;
		g_model_on = 1;
		g_sil_bug = (uint32_t)bug;
		g_groups = 0;
		wr8(FFXI_SCENE_SKIN_FORCE, 1);
		wr8(MODEL + 0xb8, 0);
		check(gxchars_mesh_draw(&g, RES, MODEL, PAL, NB) == 1 &&
			      g_groups == 0,
		      "charssil B dry: the game drew, nothing of ours");
		g_model_on = 0;
		g_sil_bug = 0;
		g_now += 3000000000ull;
		g_log[0] = 0;
		next_frame();
		const char *dl = strstr(g_log, "stage B dry: meshes compared ");
		const char *sl =
			strstr(g_log, "silhouette dry: meshes compared 1 (");
		if (!bug) {
			check(dl && strstr(dl, "compared 1 (") &&
				      strstr(dl, "different 0") && sl,
			      "charssil B dry: both forms of the pass the model's");
			if (dl && !strstr(dl, "different 0"))
				printf("%s\n", dl);
		} else {
			check(dl && strstr(dl, "different 1") &&
				      strstr(dl, "rs[60]"),
			      "charssil B dry: a wrong factor at Begin found and named");
			if (dl && !strstr(dl, "rs[60]"))
				printf("%s\n", dl);
		}
	}
	unsetenv("FFXI_GX_CHARS_BDRY"), unsetenv("FFXI_GX_CHARS"),
		unsetenv("FFXI_GX_CHARS_SIL"), unsetenv("FFXI_GX_CHARS_LOG");
	g_pre = NULL;
	g_windowed = 0;
	write_guest();
}

/*
 * the picture: the CPU path and the new
 */
static uint8_t g_frame[WW * H * 4];

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	return va < MEM && bytes <= MEM - va ? rt_guest_base + va : NULL;
}
static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	(void)bytes;
	/*
	 * (the fallback's copies are not followed, as gfx_gx.c's mem_watch does
	 * not follow its scratch: the device looks at the bytes itself)
	 */
	return va >= FB && va < FB + 0x40000u ? 0u : 1u;
}
static bool arena_written(void *ctx, uint32_t va, uint32_t bytes,
			  uint32_t stamp)
{
	(void)ctx;
	(void)va;
	(void)bytes;
	return stamp != 1u;
}

/*
 * FFXI's character state: the material's colours, two directional lights (the
 * sun past 1), the texture twice and the factor twice, alpha tested, no culling
 */
static void character_state(WlD3d8Device *dev)
{
	WlD3d8Material mat;
	WlD3d8Light l;
	WlD3d8Image im;
	static const float dirs[2][3] = { { 0.3f, -0.2f, 0.93f },
					  { -0.5f, 0.1f, 0.86f } };
	static const float cols[2][3] = { { 1.2f, 0.835f, 0.424f },
					  { 0.3f, 0.3f, 0.4f } };
	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f,
	mat.diffuse[3] = 1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
	wl_d3d8_set_material(dev, &mat);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_COLORVERTEX, 0);
	for (unsigned int i = 0; i < 2; ++i) {
		memset(&l, 0, sizeof(l));
		l.type = 3;
		memcpy(l.diffuse, cols[i], sizeof(cols[i]));
		memcpy(l.direction, dirs[i], sizeof(dirs[i]));
		wl_d3d8_set_light(dev, i, &l);
		wl_d3d8_light_enable(dev, i, 1);
	}
	for (uint32_t k = 0; k < 16; ++k)
		wr32(TEX + 4 * k,
		     0xFF000000u | (k * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
	memset(&im, 0, sizeof(im));
	im.key = 0x5000u;
	im.data_va = TEX;
	im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
	wl_d3d8_set_texture(dev, 0, &im);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 5u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP, 5u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG1, 3u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG2, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_TEXTUREFACTOR, 0x80706050u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAREF, 0x45);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAFUNC, 0x204u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE, 0);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 1);
}

enum How { OLD, NEW_LIST, NEW_GATHER, NEW_FALLBACK, GROUP_LIST, GROUP_GATHER };
/* the game's draws of the mesh: (first index, count, D3DPT) */
static const uint32_t DRAWS[3][3] = { { 0, LIST_INDICES / 2, 4 },
				      { LIST_INDICES / 2, LIST_INDICES / 2, 4 },
				      { LIST_INDICES, STRIP_INDICES, 5 } };

static uint32_t g_fallback_vertices;
/* the three draws as one display list (GROUP_LIST); 1 when made */
static uint32_t record_group(WlD3d8Device *dev, const uint32_t prims[3],
			     const uint32_t *ip[3], const uint32_t counts[3],
			     void **gmem, WlGxDirectList *glist)
{
	uint32_t room = wl_d3d8_external_room_n(dev, 3, prims, counts);

	free(*gmem);
	*gmem = NULL;
	if (!room || posix_memalign(gmem, 32, room) != 0)
		return 0;
	return wl_d3d8_external_record_n(dev, 3, prims, ip, counts, *gmem, room,
					 glist) ?
		       1 :
		       0;
}

/* draw d's own display list (NEW_LIST), or NULL */
static WlGxDirectList *record_draw(WlD3d8Device *dev, int d,
				   const uint32_t *idx)
{
	uint32_t room =
		wl_d3d8_external_room(dev, DRAWS[d][2] + 1, DRAWS[d][1]);
	void *mem = NULL;
	WlGxDirectList *l = (WlGxDirectList *)calloc(1, sizeof(*l));

	if (room && posix_memalign(&mem, 32, room) == 0 &&
	    wl_d3d8_external_record(dev, DRAWS[d][2] + 1, idx, DRAWS[d][1], mem,
				    room, l))
		return l;
	free(l);
	free(mem);
	return NULL;
}

static uint32_t draw_frames(enum How how, uint32_t *lists_made,
			    uint32_t *lists_called)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	static const float proj[16] = { 1.299f,
					0,
					0,
					0,
					0,
					1.732f,
					0,
					0,
					0,
					0,
					50.0f / 49.0f,
					1,
					0,
					0,
					-50.0f / 49.0f,
					0 };
	WlGxSoftConfig soft;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, g_bw, H, 0.0f, 1.0f };

	write_guest();
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&dc, 0, sizeof(dc));
	dc.width = g_bw;
	dc.height = H;
	dc.anamorphic_w = g_bw > W ? W : 0; /* (16:9: anamorphic) */
	dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch,
	dc.mem.written = arena_written;
	(void)wl_d3d8_create(&dc, &dev);
	wl_d3d8_set_vbcache(dev, 256u);
	wl_d3d8_set_viewport(dev, &vp);
	character_state(dev);
	wl_d3d8_set_transform(dev, 0, ident);
	wl_d3d8_set_transform(dev, 1, proj);
	wl_d3d8_set_fvf(dev, 0x112u); /* XYZ | NORMAL | TEX1 */
	struct GxcMesh m;
	int ok = gxc_build(&m, RES, UVMEM, TOTAL * 8);
	static float pal[NB * 16];

	gxc_palette(PAL, NB, pal);
	static float pos[2][TOTAL * 3] __attribute__((aligned(32))),
		nrm[2][TOTAL * 3] __attribute__((aligned(32)));
	static float rp[TOTAL][3], rn[TOTAL][3];
	uint32_t lit = 0;

	for (int f = 0; f < 3 && ok; ++f) {
		float a = 0.2f + 0.05f * (float)f, ca = cosf(a), sa = sinf(a);
		const float world[16] = { ca, 0, -sa, 0, 0,    1,    0,	   0,
					  sa, 0, ca,  0, 0.0f, 0.1f, 4.0f, 1 };
		wl_d3d8_set_transform(dev, 6, world);
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		if (how == GROUP_LIST || how == GROUP_GATHER) {
			/*
			 * stage B (gfx_gx.c native_group): the mesh's draws one
			 * group, one external draw begun for both passes, the
			 * arrays re-pointed for the second; by index one
			 * display list of the three draws called for each, or
			 * each draw gathered
			 */
			static WlGxDirectList glist;
			static void *gmem;
			float box[6];

			for (int pass = 0; pass < 2; ++pass)
				gxc_skin(&m, pal, NB, pass, pos[pass],
					 nrm[pass], box);
			static uint32_t idx[3][LIST_INDICES];
			uint32_t prims[3], counts[3], lo, hi;
			const uint32_t *ip[3];

			for (int d = 0; d < 3; ++d) {
				gfx_native_indices(
					rt_guest_base + IB + 2 * DRAWS[d][0],
					DRAWS[d][1], idx[d], &lo, &hi);
				prims[d] = DRAWS[d][2] + 1,
				counts[d] = DRAWS[d][1], ip[d] = idx[d];
			}
			WlD3d8External x;

			memset(&x, 0, sizeof(x));
			x.position = pos[0], x.normal = nrm[0],
			x.texcoord = m.tex;
			x.position_stride = 12, x.normal_stride = 12,
			x.texcoord_stride = 8;
			x.box_known = true;
			memcpy(x.box_lo, box, 12);
			memcpy(x.box_hi, box + 3, 12);
			x.gather = how == GROUP_GATHER;
			unsigned int why = 0;

			if (!wl_d3d8_external_begin(dev, &x, &why)) {
				printf("external draw refused: %s\n",
				       wl_d3d8_ext_why_name(why));
				ok = 0;
			}
			for (int pass = 0; pass < 2 && ok; ++pass) {
				if (pass) {
					x.position = pos[1];
					x.normal = nrm[1];
					ok &= wl_d3d8_external_arrays(dev, &x);
				}
				if (how == GROUP_LIST) {
					if (f == 0 && pass == 0)
						*lists_made += record_group(
							dev, prims, ip, counts,
							&gmem, &glist);
					if (wl_d3d8_external_call(dev, &glist))
						++*lists_called;
					else
						ok = 0;
				} else
					for (int d = 0; d < 3; ++d)
						wl_d3d8_external_send(
							dev, prims[d], ip[d],
							counts[d]);
			}
			if (ok)
				wl_d3d8_external_end(dev);
		}
		for (int pass = 0;
		     pass < 2 && how != GROUP_LIST && how != GROUP_GATHER;
		     ++pass) {
			if (how == OLD) {
				/*
				 * the game's skinned buffer: its floats in
				 * guest memory, one buffer a pass (the stride
				 * 32)
				 */
				ref_skin(pass, rp, rn);
				/*
				 * (a new one each: the watch never says
				 * written)
				 */
				uint32_t vb = VB + (uint32_t)pass * 0x8000u +
					      (uint32_t)f * 0x10000u;
				for (int i = 0; i < TOTAL; ++i) {
					for (int c = 0; c < 3; ++c) {
						wrf32(vb + 32 * i + 4 * c,
						      rp[i][c]);
						wrf32(vb + 32 * i + 12 + 4 * c,
						      rn[i][c]);
					}
					wrf32(vb + 32 * i + 24, g_uv[i][0]);
					wrf32(vb + 32 * i + 28, g_uv[i][1]);
				}
				wl_d3d8_set_stream_source(dev, 0, vb, 32);
				for (int d = 0; d < 3; ++d)
					wl_d3d8_draw_indexed_vertices(
						dev, DRAWS[d][2] + 1,
						DRAWS[d][1],
						IB + 2 * DRAWS[d][0]);
				continue;
			}
			float box[6];

			gxc_skin(&m, pal, NB, pass, pos[pass], nrm[pass], box);
			if (how == NEW_FALLBACK) {
				/*
				 * gfx_gx.c's fallback: each draw's range of the
				 * arrays as the guest's vertices, its indices
				 * rebased
				 */
				const uint32_t *P =
					(const uint32_t *)(const void *)
						pos[pass];
				const uint32_t *N =
					(const uint32_t *)(const void *)
						nrm[pass];
				for (int d = 0; d < 3; ++d) {
					uint32_t idx[LIST_INDICES], lo, hi,
						n = DRAWS[d][1];
					/*
					 * (a new place each: the test's memory
					 * watch never says written, as the old
					 * way's buffers)
					 */
					uint32_t fb =
						FB +
						0x2000u * (uint32_t)(6 * f +
								     3 * pass +
								     d);
					gfx_native_indices(
						rt_guest_base + IB +
							2 * DRAWS[d][0],
						n, idx, &lo, &hi);
					gfx_native_guest(
						P, N, m.tex, lo, hi, idx, n,
						rt_guest_base + fb,
						rt_guest_base + fb +
							32 * (hi - lo + 1));
					wl_d3d8_set_fvf(dev, 0x112u);
					wl_d3d8_draw_indexed_vertices_up(
						dev, DRAWS[d][2] + 1, n,
						fb + 32 * (hi - lo + 1), fb,
						32);
					g_fallback_vertices += hi - lo + 1;
				}
				continue;
			}
			WlD3d8External x;

			memset(&x, 0, sizeof(x));
			x.position = pos[pass], x.normal = nrm[pass],
			x.texcoord = m.tex;
			x.position_stride = 12, x.normal_stride = 12,
			x.texcoord_stride = 8;
			x.box_known = true;
			memcpy(x.box_lo, box, 12);
			memcpy(x.box_hi, box + 3, 12);
			x.gather = how == NEW_GATHER;
			for (int d = 0; d < 3; ++d) {
				unsigned int why = 0;
				uint32_t idx[LIST_INDICES], lo, hi;
				/*
				 * (the game's indices, little-endian, read as
				 * the back end does)
				 */
				gfx_native_indices(rt_guest_base + IB +
							   2 * DRAWS[d][0],
						   DRAWS[d][1], idx, &lo, &hi);
				if (!wl_d3d8_external_begin(dev, &x, &why)) {
					printf("external draw refused: %s\n",
					       wl_d3d8_ext_why_name(why));
					ok = 0;
					break;
				}
				if (how == NEW_LIST) {
					void **slot = gxc_group(&m, DRAWS[d][0],
								DRAWS[d][1],
								DRAWS[d][2]);
					WlGxDirectList *l =
						slot ? (WlGxDirectList *)*slot :
						       NULL;
					if (!l && slot) {
						l = record_draw(dev, d, idx);
						*slot = l;
						*lists_made += l != NULL;
					}
					if (l && wl_d3d8_external_call(dev, l))
						++*lists_called;
					else
						wl_d3d8_external_send(
							dev, DRAWS[d][2] + 1,
							idx, DRAWS[d][1]);
				} else
					wl_d3d8_external_send(dev,
							      DRAWS[d][2] + 1,
							      idx, DRAWS[d][1]);
				wl_d3d8_external_end(dev);
			}
		}
		wl_d3d8_present(dev);
		(void)wl_d3d8_read_frame(dev, g_frame, g_bw, H);
		frame_log(g_bw > W ? "gxchars_wide" : "gxchars", g_frame, g_bw,
			  H);
	}
	for (uint32_t i = 0; i < (uint32_t)g_bw * H; ++i)
		lit += (g_frame[4 * i] | g_frame[4 * i + 1] |
			g_frame[4 * i + 2]) != 0;
	WlD3d8DrawStats st;

	wl_d3d8_draw_stats(dev, &st);
	if (st.ff_cpu_draws)
		printf("the processor lit %u draws\n",
		       (unsigned int)st.ff_cpu_draws),
			ok = 0;
	wl_d3d8_destroy(dev);
	wl_gxsoft_detach();
	wl_gx_shutdown();
	if (ok) {
		for (uint32_t i = 0; i < m.ngroups; ++i) {
			WlGxDirectList *l = (WlGxDirectList *)m.groups[i].list;

			if (l)
				free((void *)l->data);
		}
		gxc_free(&m, free);
	}
	return ok ? lit : 0;
}

static void test_picture(void)
{
	static uint8_t ref[WW * H * 4];
	uint32_t made = 0, called = 0;
	uint32_t lit_old = draw_frames(OLD, &made, &called);

	memcpy(ref, g_frame, sizeof(ref));
	check(lit_old > 3000, "the old way draws the mesh");
	for (int how = NEW_LIST; how <= GROUP_GATHER; ++how) {
		made = called = 0;
		g_fallback_vertices = 0;
		uint32_t lit = draw_frames((enum How)how, &made, &called);
		uint32_t n = 0, worst = 0;

		for (uint32_t i = 0; i < sizeof(ref); ++i) {
			uint32_t d = ref[i] > g_frame[i] ?
					     (uint32_t)(ref[i] - g_frame[i]) :
					     (uint32_t)(g_frame[i] - ref[i]);
			n += d != 0;
			worst = d > worst ? d : worst;
		}
		static const char *const names[] = {
			"",
			"by display lists",
			"gathered",
			"the back end's fallback",
			"stage B's group: one list of the draws, both passes",
			"stage B's group, gathered"
		};
		printf("picture %s: %u pixels lit (the old way %u), %u of %u bytes differ, at most by %u; display lists made %u, called %u\n",
		       names[how], lit, lit_old, n, (unsigned int)sizeof(ref),
		       worst, made, called);
		char what[160];

		snprintf(
			what, sizeof(what),
			"the new way's picture (%s) the old way's, byte for byte",
			names[how]);
		check(lit == lit_old && n == 0, what);
		if (how == NEW_FALLBACK)
			check(g_fallback_vertices < 3u * 2u * 2u * TOTAL,
			      "the fallback copies each draw's range, not the mesh");
		if (how == NEW_LIST)
			check(made == 3 && called == 18,
			      "a display list a draw (both passes call it), called at every frame");
		if (how == GROUP_LIST)
			check(made == 1 && called == 6,
			      "stage B: one display list of the group's draws, called for each pass at every frame");
	}
}

/*
 * the G1 count: a mesh made by hand against counts worked out from its
 * numbers
 */
static void test_g1count(void)
{
	float rest[4 * 16];

	memset(rest, 0, sizeof(rest));
	for (int b = 0; b < 4; ++b)
		rest[16 * b] = rest[16 * b + 5] = rest[16 * b + 10] =
			rest[16 * b + 15] = 1.0f,
			  rest[16 * b + 12] = (float)b;
	/*
	 * two rigid vertices (bones 0, 1) and four weighted: 2 (0,1,w .5)
	 * consistent; 3 (0,1,w .5) not (5 apart); 4 (0,2,w .25) consistent; 5
	 * weight 0 on its first side (a rigid vertex of bone 2)
	 */
	static float wgt[4 * 14];
	static uint8_t bones[6 * 4];
	static uint16_t dupof[1];
	static uint32_t idx[16];
	float pa[4][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 0, 0, 0 } };
	float pb[4][3] = { { 0, 0, 0 }, { 5, 0, 0 }, { -1, 1, 0 }, { 0 } };
	float w[4] = { 0.5f, 0.5f, 0.25f, 0.0f };

	for (int i = 0; i < 4; ++i) {
		float *o = wgt + 14 * i;

		o[0] = w[i] * pa[i][0], o[1] = w[i] * pa[i][1],
		o[2] = w[i] * pa[i][2], o[3] = w[i], o[4] = o[5] = 0,
		o[6] = w[i];
		o[7] = (1 - w[i]) * pb[i][0], o[8] = (1 - w[i]) * pb[i][1],
		o[9] = (1 - w[i]) * pb[i][2], o[10] = 1 - w[i];
		o[11] = o[12] = 0;
		o[13] = 1 - w[i];
	}
	const uint8_t bn[6][2] = { { 0, 0 }, { 1, 1 }, { 0, 1 },
				   { 0, 1 }, { 0, 2 }, { 1, 2 } };
	for (int v = 0; v < 6; ++v) {
		bones[4 * v] = bn[v][0];
		bones[4 * v + 1] = bn[v][1];
	}
	struct GxcMesh m;

	memset(&m, 0, sizeof(m));
	m.nr = 2, m.nw = 4, m.total = 6, m.wgt = wgt, m.bones = bones,
	m.dupof = dupof;
	const uint32_t tri[9] = { 0, 1, 2, 2, 3, 4, 3, 4, 5 };

	memcpy(idx, tri, sizeof(tri));
	struct GxcStep st;

	memset(&st, 0, sizeof(st));
	st.kind = 3;
	st.prim = 4;
	st.first = 0;
	st.count = 9;
	st.seg = 0;
	struct GxcProg g;

	memset(&g, 0, sizeof(g));
	g.steps = &st;
	g.nsteps = 1;
	g.idx = idx;
	g.nidx = 9;
	g.nsegs = 1;
	struct GxcG1 c;

	check(gxc_g1_count(&m, &g, rest, 4, &c) == 1, "g1count: counted");
	check(c.wcmp == 3 && c.wdeg == 1 && c.wnorest == 0 && c.wsum_off == 0,
	      "g1count: three compared, one with weight 0");
	check(c.wok[0] == 2 && c.wok[1] == 2 && c.wok[2] == 2 &&
		      c.wok[3] == 2 && fabsf(c.dmax - 5.0f) < 1e-5f,
	      "g1count: two of three within every epsilon, the other 5 apart");
	check(c.nok[1] == 3, "g1count: the normals' directions agree");
	check(c.nslot == 5 && c.nenv == 2 && c.nrig == 3 && c.npair == 2 &&
		      c.nenv_q == 2,
	      "g1count: five slots, two envelopes");
	check(c.nseg == 1 && c.seg_slots == 5 && c.seg_env == 2 &&
		      c.seg_rig == 3 && c.seg_max == 5,
	      "g1count: one segment of five slots");
	check(c.npk == 1 && c.pk_slots == 5 && c.pk_env == 2 && c.pk_max == 5 &&
		      c.pk_lb == 1,
	      "g1count: one packet");
	check(c.ntri == 3 && c.rtouch == 2 && c.wtouch == 4,
	      "g1count: three triangles, every vertex used");
	check(c.dl_bytes == 10u * 5 + 3 + 7 * 9 && c.nkeys == 5 && c.keys,
	      "g1count: the list's bytes (5 slots' loads, a primitive of 9 references)");
	free(c.keys);
	/*
	 * the same without the rest pose: the weighted vertices not compared;
	 * and 12 rigid slots in four triangles: two packets
	 */
	check(gxc_g1_count(&m, &g, NULL, 0, &c) == 1 && c.wcmp == 0 &&
		      c.wnorest == 3,
	      "g1count: no rest pose, none compared");
	free(c.keys);
	static uint8_t b12[12 * 4];

	for (int v = 0; v < 12; ++v)
		b12[4 * v] = b12[4 * v + 1] = (uint8_t)v;
	struct GxcMesh r;

	memset(&r, 0, sizeof(r));
	r.nr = 12;
	r.total = 12;
	r.bones = b12;
	r.dupof = dupof;
	for (uint32_t i = 0; i < 12; ++i)
		idx[i] = i;
	st.count = 12;
	g.nidx = 12;
	check(gxc_g1_count(&r, &g, NULL, 0, &c) == 1 && c.npk == 2 &&
		      c.pk_slots == 12 && c.pk_max == 9 && c.pk_lb == 2 &&
		      c.nenv == 0,
	      "g1count: twelve slots in four triangles make two packets (9 and 3)");
	check(c.dl_bytes == 10u * 12 + (3 + 7 * 9) + (3 + 7 * 3),
	      "g1count: their list's bytes");
	free(c.keys);
	/*
	 * a strip of five triangles, each vertex its own bone: slots 3, 4, 5,
	 * 6, 7 ... one packet of 7, one primitive of 7 references
	 */
	for (uint32_t i = 0; i < 7; ++i)
		idx[i] = i;
	st.prim = 5;
	st.count = 7;
	g.nidx = 7;
	check(gxc_g1_count(&r, &g, NULL, 0, &c) == 1 && c.npk == 1 &&
		      c.pk_slots == 7 && c.ntri == 5 &&
		      c.dl_bytes == 70u + 3 + 7 * 7,
	      "g1count: a strip stays one primitive of count + 2 references");
	free(c.keys);
}

/*
 * the G1 count, level 2 (gxc_g1_count2): meshes made by hand against counts
 * worked out from their numbers
 */
static void test_g1count2(void)
{
	float rest[4 * 16];

	memset(rest, 0, sizeof(rest));
	for (int b = 0; b < 4; ++b)
		rest[16 * b] = rest[16 * b + 5] = rest[16 * b + 10] =
			rest[16 * b + 15] = 1.0f,
			  rest[16 * b + 12] = (float)b;
	/*
	 * three rigid vertices: 0 (bone 0, mirrored by bone 0 on axis x, x = 0:
	 * on the seam), 1 (the same bones, x = 1), 2 (bone 1, mirror bone 2, no
	 * axis); three weighted: 3 (bones 0 1, w .5, consistent, unit normals),
	 * 4 (bones 0 2, w .25, its two points 5e-5 apart, mirror axis x on the
	 * first), 5 (as 3 but its second normal 0.6 long)
	 */
	static float rig[3 * 6], wgt[3 * 14];
	static uint8_t bones[6 * 4], axes[6];
	static uint16_t dupof[1];
	static uint32_t idx[16];
	const float rx[3] = { 0, 1, 3 };

	for (int i = 0; i < 3; ++i)
		rig[6 * i] = rx[i], rig[6 * i + 1] = 1, rig[6 * i + 2] = 2,
			rig[6 * i + 5] = 1;
	const float wa[3] = { 0.5f, 0.25f, 0.5f },
		    nbl[3] = { 0.5f, 0.75f, 0.6f },
		    pbx[3] = { 0.0f, -1.0f + 5e-5f, 0.0f };
	for (int i = 0; i < 3; ++i) {
		float *o = wgt + 14 * i;
		float wb = 1 - wa[i];

		o[0] = wa[i];
		o[3] = wa[i];
		o[6] = wa[i];
		o[7] = wb * pbx[i];
		o[10] = wb;
		o[13] = nbl[i];
	}
	const uint8_t bn[6][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 },
				   { 1, 1, 2, 2 }, { 0, 1, 0, 1 },
				   { 0, 2, 0, 2 }, { 0, 1, 0, 1 } };
	for (int v = 0; v < 6; ++v)
		memcpy(bones + 4 * v, bn[v], 4);
	axes[0] = axes[1] = 5, axes[2] = 0, axes[3] = 0, axes[4] = 1,
	axes[5] = 0;
	struct GxcMesh m;

	memset(&m, 0, sizeof(m));
	m.nr = 3, m.nw = 3, m.total = 6, m.rig = rig, m.wgt = wgt,
	m.bones = bones, m.axes = axes, m.dupof = dupof;
	const uint32_t tri[9] = { 0, 1, 2, 2, 3, 4, 4, 5, 0 };

	memcpy(idx, tri, sizeof(tri));
	struct GxcStep st;

	memset(&st, 0, sizeof(st));
	st.kind = 3;
	st.prim = 4;
	st.first = 0;
	st.count = 9;
	st.seg = 0;
	struct GxcProg g;

	memset(&g, 0, sizeof(g));
	g.steps = &st;
	g.nsteps = 1;
	g.idx = idx;
	g.nidx = 9;
	g.nsegs = 1;
	struct GxcG1b c;

	check(gxc_g1_count2(&m, &g, rest, 4, 1, &c) == 1, "g1count2: counted");
	check(c.ncmp == 3 && c.vok[0] == 2 && c.vok[1] == 2 &&
		      fabsf(c.vmax - 0.2f) < 1e-4f,
	      "g1count2: two normals agree as vectors, one 0.2 away");
	check(c.lena_ok == 3 && c.lenb_ok == 2 && c.lenr_ok == 2,
	      "g1count2: the normals' lengths follow the weights but for one");
	check(c.gap_ok[0] == 2 && c.gap_ok[1] == 2 && c.gap_ok[2] == 3 &&
		      fabsf(c.gmax - 5e-5f) < 2e-6f,
	      "g1count2: the gap's distribution (two at 0, one at 5e-5)");
	check(c.nslot0 == 4 && c.nslot2 == 5 && c.nslot2_nm == 4 &&
		      c.nslot_wide == 6 && c.nenv2 == 2,
	      "g1count2: slots 4 over pass 0, 5 over both halves (the mark costs one), 6 widened with the normals' lengths");
	check(c.ninv == 3 && c.ninv_axis == 1,
	      "g1count2: three mirror-invariant vertices, one on a seam (axis and a zero coordinate)");
	check(c.nseg == 1 && c.seg_slots2 == 5 && c.seg_max2 == 5 &&
		      c.npk2 == 1 && c.pk_slots2 == 5,
	      "g1count2: one segment, one packet of five");
	check(c.ntri == 3 && c.nops == 1 && c.loads == 5 && c.cut_list == 1 &&
		      c.cut_strip == 0 && c.nprim == 2 && c.nref == 9,
	      "g1count2: five loads, a cut before the second triangle (it needs two more), two primitives of nine references");
	check(c.list_lit == 128 && c.list_unlit == 96 && c.cols == 192 &&
		      c.tab == 160,
	      "g1count2: bytes (119 and 76 padded to 32, two columns of 96, 5 slots)");
	/* the same mesh not mirrored: the CPU path's keys */
	check(gxc_g1_count2(&m, &g, NULL, 0, 0, &c) == 1 && c.ncmp == 0 &&
		      c.nslot0 == 4 && c.nslot2 == 4 && c.ninv == 0 &&
		      c.nslot_wide == 5,
	      "g1count2: unmirrored keys are pass 0's (no rest pose: nothing compared)");
	check(gxc_g1_count2(&m, NULL, rest, 4, 1, &c) == 1 && c.ncmp == 3 &&
		      c.nops == 0 && c.cols == 192,
	      "g1count2: no program, the vertices alone");
	/*
	 * twelve rigid slots and a revisit: the allocator keeps what is needed
	 * again; the greedy packets reload
	 */
	static uint8_t b12[12 * 4];

	for (int v = 0; v < 12; ++v)
		b12[4 * v] = b12[4 * v + 1] = (uint8_t)v;
	struct GxcMesh r;

	memset(&r, 0, sizeof(r));
	r.nr = 12;
	r.total = 12;
	r.bones = b12;
	r.dupof = dupof;
	const uint32_t t5[15] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2
	};
	memcpy(idx, t5, sizeof(t5));
	st.count = 15;
	g.nidx = 15;
	check(gxc_g1_count2(&r, &g, NULL, 0, 0, &c) == 1 && c.nslot2 == 12 &&
		      c.loads == 12 && c.pk_slots2 == 15 && c.npk2 == 2 &&
		      c.cut_list == 3 && c.nprim == 4 && c.nref == 15,
	      "g1count2: twelve loads where the packets reload fifteen (the three kept for the last triangle), three cuts");
	check(c.list_lit == 256 && c.list_unlit == 160,
	      "g1count2: 237 and 147 bytes padded");
	/*
	 * a strip of ten triangles over twelve slots: a pair's loads go before
	 * its even triangle, each cut re-sending two vertices
	 */
	for (uint32_t i = 0; i < 12; ++i)
		idx[i] = i;
	st.prim = 5;
	st.count = 12;
	g.nidx = 12;
	check(gxc_g1_count2(&r, &g, NULL, 0, 0, &c) == 1 && c.ntri == 10 &&
		      c.loads == 12 && c.cut_strip == 4 && c.resend == 8 &&
		      c.nprim == 5 && c.nref == 20 && c.cut_list == 0,
	      "g1count2: a strip of ten triangles: twelve loads, four restarts re-sending eight vertices, twenty references");
	check(c.list_lit == 288 && c.list_unlit == 192,
	      "g1count2: 275 and 175 bytes padded");
}

/*
 * the palette skin's core (gxc_pal_*): a mesh made at random from a rest
 * pose; its slots, lists, composition and dry check
 */
static uint32_t pr_state = 0x1234567u;
static double prf(void) /* 0..1 */
{
	pr_state ^= pr_state << 13, pr_state ^= pr_state >> 17,
		pr_state ^= pr_state << 5;
	return (double)(pr_state >> 8) / 16777216.0;
}
static void pr_rot(double R[9]) /* a random orthonormal 3x3 (rows) */
{
	double a[9];

	for (int i = 0; i < 9; ++i)
		a[i] = prf() * 2 - 1;
	for (int r = 0; r < 3; ++r) {
		for (int q = 0; q < r; ++q) {
			double d = 0;

			for (int c = 0; c < 3; ++c)
				d += a[3 * r + c] * a[3 * q + c];
			for (int c = 0; c < 3; ++c)
				a[3 * r + c] -= d * a[3 * q + c];
		}
		double l = 0;

		for (int c = 0; c < 3; ++c)
			l += a[3 * r + c] * a[3 * r + c];
		l = sqrt(l);
		for (int c = 0; c < 3; ++c)
			a[3 * r + c] /= l;
	}
	memcpy(R, a, sizeof(a));
}

enum {
	PNB = 14,
	PNR = 90,
	PNW = 110,
	PND = 8,
	PNV = PNR + PNW,
	PTOTAL = PNV + PND,
	PIDX = 1200
};
struct PalFix {
	struct GxcMesh m;
	struct GxcProg g;
	struct GxcStep steps[8];
	uint32_t idx[PIDX];
	float rig[PNR * 6], wgt[PNW * 14];
	uint8_t bones[PNV * 4], axes[PNV];
	uint16_t dupof[PND], dstart[PNV + 2], dto[PND];
	struct GxcSeg segs[4];
	float rest[PNB * 16], pm[PNB * 16];
	float P[12], N[9];
	int seams;
};
static struct PalFix g_pf;

static void pal_pose(struct PalFix *f)
{
	for (int b = 0; b < PNB; ++b) {
		/*
		 * the actor's pose: a turn, a scale and a little shear, far out
		 * in the world
		 */
		double Q[9];

		pr_rot(Q);
		const double sc = 0.8 + 0.4 * prf();
		float *q = f->pm + 16 * b;

		memset(q, 0, 64);
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				q[4 * i + j] =
					(float)(sc * Q[3 * i + j] +
						(i != j ? 0.04 * (prf() - 0.5) :
							  0.0));
		q[12] = (float)(prf() * 600 - 300), q[13] = (float)(prf() * 20),
		q[14] = (float)(prf() * 600 - 300), q[15] = 1.0f;
	}
	double R[9];

	pr_rot(R);
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j) {
			f->P[4 * i + j] = (float)R[3 * i + j];
			f->N[3 * i + j] = (float)R[3 * i + j];
		}
	f->P[3] = (float)(prf() * 400 - 200), f->P[7] = (float)(prf() * 40),
	f->P[11] = (float)(prf() * 500 + 50);
}

/*
 * a mesh with every case the design lists: rigid and weighted vertices
 * consistent with a random rest pose (a rotation a bone), mirror bones and
 * axes, seam vertices (two bones with translation-only rest poses, a zero on
 * the mirror axis), a weight of 1 (rigid in all but its sum) and one of 0.5 on
 * one side (an envelope of one bone), duplicates, three segments of lists and
 * strips
 */
static void pal_make(struct PalFix *f, int oneside)
{
	memset(f, 0, sizeof(*f));
	for (int b = 0; b < PNB; ++b) {
		double R[9];

		pr_rot(R);
		float *r = f->rest + 16 * b;

		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				r[4 * i + j] = (float)R[3 * i + j];
		r[12] = (float)(prf() * 4 - 2), r[13] = (float)(prf() * 4 - 2),
		r[14] = (float)(prf() * 4 - 2), r[15] = 1.0f;
		/*
		 * the seam bones: no turn, a move along y and z only between
		 * them
		 */
		if (b >= 12) {
			memset(r, 0, 64);
			r[0] = r[5] = r[10] = r[15] = 1.0f;
			r[12] = 0.5f, r[13] = b == 12 ? 1.0f : 3.0f,
			r[14] = b == 12 ? 2.0f : -1.0f;
		}
	}
	pal_pose(f);
	struct GxcMesh *m = &f->m;

	m->nr = PNR, m->nw = PNW, m->nd = PND, m->total = PTOTAL,
	m->rig = f->rig, m->wgt = f->wgt, m->bones = f->bones,
	m->axes = f->axes;
	m->dupof = f->dupof;
	m->dstart = f->dstart;
	m->dto = f->dto;
	for (uint32_t v = 0; v < PNV; ++v) {
		uint8_t *bo = f->bones + 4 * v;
		const uint32_t a = (uint32_t)(prf() * 12) % 12,
			       b = (a + 1 + (uint32_t)(prf() * 11)) % 12;
		bo[0] = (uint8_t)a, bo[1] = (uint8_t)b,
		bo[2] = (uint8_t)(prf() < 0.3 ? a : a ^ 1),
		bo[3] = (uint8_t)(prf() < 0.3 ? b : b ^ 1);
		const uint32_t ax = (uint32_t)(prf() * 4) & 3u,
			       bx = (uint32_t)(prf() * 4) & 3u;
		f->axes[v] = (uint8_t)(ax | bx << 2);
		if (v < PNR) {
			float *r = f->rig + 6 * v;

			for (int c = 0; c < 3; ++c)
				r[c] = (float)(prf() * 2 - 1);
			double n[3] = { prf() - 0.5, prf() - 0.5, prf() - 0.5 },
			       l = sqrt(n[0] * n[0] + n[1] * n[1] +
					n[2] * n[2]);
			for (int c = 0; c < 3; ++c)
				r[3 + c] = (float)(n[c] / l);
			bo[1] = bo[0], bo[3] = bo[2],
			f->axes[v] = (uint8_t)(ax | ax << 2);
			/*
			 * a seam vertex of a rigid bone: its mirror bone is
			 * itself, the axis' coordinate 0
			 */
			if (v % 9 == 4) {
				const uint32_t sx = 1 + v % 3;

				bo[0] = bo[1] = bo[2] = bo[3] =
					(uint8_t)(v & 7),
				f->axes[v] = (uint8_t)(sx | sx << 2),
				r[sx - 1] = 0.0f, ++f->seams;
			}
			continue;
		}
		float *w = f->wgt + 14 * (v - PNR);
		const uint32_t kind = (v - PNR) % 23;
		double wa = 0.1 + 0.8 * prf(), wb = 1.0 - wa;
		double pA[3] = { prf() * 2 - 1, prf() * 2 - 1, prf() * 2 - 1 };
		double nA[3] = { prf() - 0.5, prf() - 0.5, prf() - 0.5 };
		double l = sqrt(nA[0] * nA[0] + nA[1] * nA[1] + nA[2] * nA[2]);

		for (int c = 0; c < 3; ++c)
			nA[c] /= l;
		int seam = 0;
		/*
		 * a seam envelope: the seam bones, their mirror bones
		 * themselves, axis x, pA.x = 0
		 */
		if (kind == 3)
			bo[0] = 12, bo[1] = 13, bo[2] = 12, bo[3] = 13,
			f->axes[v] = 1 | 1 << 2, pA[0] = 0.0, seam = 1,
			++f->seams;
		if (kind == 7)
			wa = 1.0,
			wb = 0.0; /* a rigid vertex in all but its sum */
		if (kind == 11) {
			wa = 0.0;
			wb = 1.0;
		}
		if (kind == 15 && oneside)
			wa = 0.5, wb = 0.0; /* an envelope of one bone */
		const float *Ra = f->rest + 16 * bo[0];
		const float *Rb = f->rest + 16 * bo[1];
		double p0[3], pB[3], n0[3], nB[3];

		for (int c = 0; c < 3; ++c)
			p0[c] = pA[0] * Ra[c] + pA[1] * Ra[4 + c] +
				pA[2] * Ra[8 + c] + Ra[12 + c],
			n0[c] = nA[0] * Ra[c] + nA[1] * Ra[4 + c] +
				nA[2] * Ra[8 + c];
		/*
		 * (a rotation's inverse is its transpose: pB = (p0 - tb) Rb^T)
		 */
		for (int c = 0; c < 3; ++c) {
			pB[c] = (p0[0] - Rb[12]) * Rb[4 * c] +
				(p0[1] - Rb[13]) * Rb[4 * c + 1] +
				(p0[2] - Rb[14]) * Rb[4 * c + 2];
			nB[c] = n0[0] * Rb[4 * c] + n0[1] * Rb[4 * c + 1] +
				n0[2] * Rb[4 * c + 2];
		}
		if (seam)
			pB[0] = 0.0;
		for (int c = 0; c < 3; ++c) {
			w[c] = (float)(wa * pA[c]),
			w[4 + c] = (float)(wa * nA[c]);
			w[7 + c] = (float)(wb * pB[c]),
			      w[11 + c] = (float)(wb * nB[c]);
		}
		w[3] = (float)wa;
		w[10] = (float)wb;
	}
	for (uint32_t i = 0; i < PND; ++i)
		f->dupof[i] = (uint16_t)(i * 17 % PNV);
	for (uint32_t i = 0; i < PND; ++i)
		f->dstart[f->dupof[i] + 1]++;
	for (uint32_t v = 0; v < PNV; ++v)
		f->dstart[v + 1] = (uint16_t)(f->dstart[v + 1] + f->dstart[v]);
	{
		uint16_t at[PNV + 1];

		memcpy(at, f->dstart, sizeof(at));
		for (uint32_t i = 0; i < PND; ++i)
			f->dto[at[f->dupof[i]]++] = (uint16_t)(PNV + i);
	}
	/*
	 * the stream: segment 0 a list op of 30 triangles and a strip of 38,
	 * segment 1 a strip of 58, segment 2 a list of 20 and a strip of 28
	 */
	static const uint32_t ops[5][3] = { { 4, 90, 0 },
					    { 5, 40, 0 },
					    { 5, 60, 1 },
					    { 4, 60, 2 },
					    { 5, 30, 2 } };
	uint32_t at = 0;

	for (int o = 0; o < 5; ++o) {
		struct GxcStep *st = &f->steps[o];

		st->kind = GXC_STEP_DRAW, st->prim = (uint8_t)ops[o][0],
		st->first = at, st->count = ops[o][1], st->seg = ops[o][2];
		for (uint32_t k = 0; k < ops[o][1]; ++k)
			f->idx[at++] = (uint32_t)(prf() * PTOTAL) % PTOTAL;
	}
	f->g.steps = f->steps, f->g.nsteps = 5, f->g.idx = f->idx,
	f->g.nidx = at, f->g.segs = f->segs, f->g.nsegs = 3;
}

struct PalNrm {
	const float *sn, *N;
	double worst;
	uint32_t n;
};
static void pal_nrm_fn(void *u, uint32_t tex, uint32_t src, uint32_t slot,
		       const float x[3], const float n[3])
{
	struct PalNrm *c = (struct PalNrm *)u;
	(void)src;
	(void)slot;
	(void)x;
	const float *s = c->sn + 3 * tex;
	double n1[3];

	for (int r = 0; r < 3; ++r)
		n1[r] = (double)c->N[3 * r] * s[0] +
			(double)c->N[3 * r + 1] * s[1] +
			(double)c->N[3 * r + 2] * s[2];
	const double l1 = sqrt(n1[0] * n1[0] + n1[1] * n1[1] + n1[2] * n1[2]),
		     l2 = sqrt((double)n[0] * n[0] + (double)n[1] * n[1] +
			       (double)n[2] * n[2]);
	if (l1 > 1e-12 && l2 > 1e-12) {
		const double d = (n1[0] * n[0] + n1[1] * n[1] + n1[2] * n[2]) /
				 (l1 * l2);
		c->worst = d < 1.0 ? fmax(c->worst, acos(d)) : c->worst;
	}
	++c->n;
}

static void test_pal_bytes(void)
{
	/*
	 * three rigid vertices of bones 0, 1, 2 and one triangle: slots 0, 1, 2
	 * in order, loaded into registers 0, 1, 2
	 */
	static float rig[3 * 6];
	static uint8_t bones[3 * 4], axes[3];
	static uint16_t dupof[1];
	static uint32_t idx[3] = { 0, 1, 2 };

	for (int i = 0; i < 3; ++i)
		rig[6 * i] = (float)i, rig[6 * i + 1] = 1.0f,
			rig[6 * i + 5] = 1.0f,
			bones[4 * i] = bones[4 * i + 1] = bones[4 * i + 2] =
				bones[4 * i + 3] = (uint8_t)i;
	struct GxcMesh m;

	memset(&m, 0, sizeof(m));
	m.nr = 3, m.total = 3, m.rig = rig, m.bones = bones, m.axes = axes,
	m.dupof = dupof;
	struct GxcStep st;

	memset(&st, 0, sizeof(st));
	st.kind = GXC_STEP_DRAW;
	st.prim = 4;
	st.count = 3;
	st.seg = 0;
	struct GxcProg g;

	memset(&g, 0, sizeof(g));
	g.steps = &st;
	g.nsteps = 1;
	g.idx = idx;
	g.nidx = 3;
	g.nsegs = 1;
	struct GxcPal *p = NULL;

	check(gxc_pal_build(&m, &g, NULL, 0, 1e-4f, 0, 1, &p) == GXC_PAL_OK &&
		      p && p->nslots == 3 && !p->mirror,
	      "pal bytes: three rigid slots, no rest pose needed");
	static const uint8_t want_lit[] = {
		0x20, 0x00, 0x00, 0xb0, 0x00, 0x28, 0x00, 0x00, 0x84,
		0x00, 0x20, 0x00, 0x01, 0xb0, 0x0c, 0x28, 0x00, 0x01,
		0x84, 0x09, 0x20, 0x00, 0x02, 0xb0, 0x18, 0x28, 0x00,
		0x02, 0x84, 0x12, 0x90, 0x00, 0x03, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x01,
		0x00, 0x01, 0x06, 0x00, 0x02, 0x00, 0x02, 0x00, 0x02
	};
	check(p && p->seg[0].bytes[0] == 64 &&
		      !memcmp(p->seg[0].list[0], want_lit, sizeof(want_lit)),
	      "pal bytes: the lit list is the loads (LOAD_INDX_A 0x20, B 0x28), the primitive and its seven-byte vertices");
	for (size_t i = sizeof(want_lit); p && i < 64; ++i)
		check(p->seg[0].list[0][i] == 0, "pal bytes: padded with NOPs");
	static const uint8_t want_unlit[] = {
		0x20, 0x00, 0x00, 0xb0, 0x00, 0x20, 0x00, 0x01, 0xb0,
		0x0c, 0x20, 0x00, 0x02, 0xb0, 0x18, 0x90, 0x00, 0x03,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00,
		0x01, 0x06, 0x00, 0x02, 0x00, 0x02
	};
	check(p && p->seg[0].bytes[1] == 64 &&
		      !memcmp(p->seg[0].list[1], want_unlit,
			      sizeof(want_unlit)),
	      "pal bytes: the unlit list has no normal loads and five-byte vertices");
	struct GxcPal *q = NULL;

	check(gxc_pal_build(&m, &g, NULL, 0, 1e-4f, 3, 0, &q) == GXC_PAL_OK &&
		      q->seg[0].list[0][30] == 0x93 && !q->seg[0].list[1],
	      "pal bytes: the primitive names its vertex attribute table; no unlit list unasked");
	check(gxc_pal_add_unlit(q, &m, &g) && q->seg[0].list[1] &&
		      q->seg[0].bytes[1] == 64 && q->seg[0].list[1][15] == 0x93,
	      "pal bytes: the unlit lists made later");
	gxc_pal_free(q);
	gxc_pal_free(p);
}

static void test_pal(void)
{
	pr_state = 0x1234567u;
	struct PalFix *f = &g_pf;

	pal_make(f, 0);
	/* the rest table: the inverses */
	struct GxcPalRest *rest = gxc_pal_rest_make(f->rest, PNB);

	check(rest && rest->n == PNB, "pal: the rest table made");
	double worst = 0;

	for (int b = 0; b < PNB; ++b)
		for (int i = 0; i < 4; ++i)
			for (int j = 0; j < 4; ++j) {
				double a = 0;

				const float *R = f->rest + 16 * b;
				const float *I = rest->inv + 16 * b;

				for (int k = 0; k < 4; ++k)
					a += (double)R[4 * i + k] *
					     I[4 * k + j];
				worst = fmax(worst,
					     fabs(a - (i == j ? 1.0 : 0.0)));
			}
	check(worst < 2e-6 && rest->ok[0] && rest->ok[13],
	      "pal: R times its inverse is the identity within float rounding");
	{
		float sing[16] = { 0 };
		struct GxcPalRest *r1 = gxc_pal_rest_make(sing, 1);

		check(r1 && !r1->ok[0],
		      "pal: a singular rest matrix is marked, not inverted");
		gxc_pal_rest_free(r1);
	}
	/* the build, and its refusals */
	struct GxcPal *pal = NULL;
	int rc = gxc_pal_build(&f->m, &f->g, rest, 1, 1e-4f, 0, 1, &pal);

	check(rc == GXC_PAL_OK && pal && pal->nslots > 20,
	      "pal: built, both halves, with unlit lists");
	if (rc != GXC_PAL_OK)
		return;
	check(pal->gmax < 1e-5f,
	      "pal: the rest gap of the made mesh is rounding-sized");
	{
		struct GxcPal *q = NULL;

		check(gxc_pal_build(&f->m, &f->g, NULL, 1, 1e-4f, 0, 0, &q) ==
				      GXC_PAL_NOREST &&
			      !q,
		      "pal: no rest pose, refused (a weighted vertex)");
		struct GxcPalRest *r4 = gxc_pal_rest_make(f->rest, 4);

		check(gxc_pal_build(&f->m, &f->g, r4, 1, 1e-4f, 0, 0, &q) ==
				      GXC_PAL_NOREST &&
			      !q,
		      "pal: a bone past the rest pose, refused");
		gxc_pal_rest_free(r4);
		check(gxc_pal_build(&f->m, NULL, rest, 1, 1e-4f, 0, 0, &q) ==
				      GXC_PAL_NOPROG &&
			      !q,
		      "pal: no program, refused");
		/* (a vertex whose two points are 2e-3 apart) */
		for (uint32_t i = 0; i < PNW; ++i)
			if (f->wgt[14 * i + 3] > 0.0f &&
			    f->wgt[14 * i + 10] > 0.0f &&
			    f->wgt[14 * i + 3] != 0.5f) {
				const float save = f->wgt[14 * i + 7];

				f->wgt[14 * i + 7] +=
					2e-3f * f->wgt[14 * i + 10];
				check(gxc_pal_build(&f->m, &f->g, rest, 1,
						    1e-4f, 0, 0,
						    &q) == GXC_PAL_GAP &&
					      !q,
				      "pal: a gap of 2e-3, refused at 1e-4");
				check(gxc_pal_build(&f->m, &f->g, rest, 1,
						    1e-2f, 0, 0,
						    &q) == GXC_PAL_OK &&
					      q,
				      "pal: the same mesh at a limit of 1e-2, built");
				gxc_pal_free(q);
				f->wgt[14 * i + 7] = save;
				break;
			}
	}
	/* the bind columns against values worked out apart */
	{
		uint32_t checked = 0, bad = 0;

		for (uint32_t i = 0; i < PNW; ++i) {
			const uint32_t v = PNR + i;
			const float *w = f->wgt + 14 * i;

			if (w[3] > 0.0f && w[10] > 0.0f) {
				const float *Ra =
					f->rest + 16 * f->bones[4 * v];
				double e = 0;

				for (int c = 0; c < 3; ++c) {
					double p0 = ((double)w[0] * Ra[c] +
						     (double)w[1] * Ra[4 + c] +
						     (double)w[2] * Ra[8 + c]) /
							    w[3] +
						    Ra[12 + c];
					double n0 = ((double)w[4] * Ra[c] +
						     (double)w[5] * Ra[4 + c] +
						     (double)w[6] * Ra[8 + c]) /
						    w[3];
					const double dp =
						p0 - pal->pos[3 * v + c];
					const double dn =
						n0 - pal->nrm[3 * v + c];

					e = fmax(e, fmax(fabs(dp), fabs(dn)));
				}
				++checked;
				bad += e > 2e-6;
			}
		}
		check(checked > 50 && !bad,
		      "pal: weighted vertices' bind positions and normals are Ra pA and Ra3 nA to rounding");
		check(pal->pos[0] == f->rig[0] && pal->nrm[2] == f->rig[5] &&
			      (((uintptr_t)pal->pos | (uintptr_t)pal->nrm) &
			       31u) == 0,
		      "pal: a rigid vertex's rows are the stored ones, the columns 32-byte aligned");
	}
	/*
	 * the slots against the counter's keys; the lists' loads,
	 * primitives and bytes against its counts
	 */
	struct GxcG1b c2;

	check(gxc_g1_count2(&f->m, &f->g, f->rest, PNB, 1, &c2) == 1,
	      "pal: the counter counted the mesh");
	uint32_t lit_bytes = 0, unlit_bytes = 0;

	for (uint32_t s = 0; s < pal->nsegs; ++s) {
		lit_bytes += pal->seg[s].bytes[0];
		unlit_bytes += pal->seg[s].bytes[1];
	}
	{
		check(pal->nslots == c2.nslot2,
		      "pal: the slot table is the counter's keys over both halves, slot for slot in number");
		check(pal->loads == c2.loads && pal->nprim == c2.nprim &&
			      pal->nref == c2.nref && pal->ntri == c2.ntri &&
			      lit_bytes == c2.list_lit &&
			      unlit_bytes == c2.list_unlit,
		      "pal: loads, primitives, vertex references, triangles and both lists' bytes are the counter's");
	}
	check(pal->loads >= pal->nslots && pal->loads <= c2.loads_ref + 8,
	      "pal: the loads between the distinct slots and the packets' reload-all");
	check(c2.cut_strip > 0 && c2.cut_list > 0,
	      "pal: the stream has cuts in lists and strips");
	check(gxc_pal_check_recipes(&f->m, pal) == 0,
	      "pal: every slot's recipe matches its vertices' bones and weights");
	/*
	 * the dry check: composition, lists, triangles, seams, over
	 * several poses and views
	 */
	struct GxcPalDry dry;

	memset(&dry, 0, sizeof(dry));
	for (int pose = 0; pose < 6; ++pose) {
		if (pose)
			pal_pose(f);
		check(gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N,
				  400.0f, &dry) == 1,
		      "pal: the dry check ran");
	}
	check(dry.halves == 12 && dry.refs > 1000 && dry.verts > 400,
	      "pal dry: both halves of six poses, every reference compared");
	check(dry.beyond_pos == 0 && dry.beyond_nrm == 0 &&
		      dry.bad_lists == 0 && dry.tris_diff == 0 &&
		      dry.seams_diff == 0 && dry.recipes_wrong == 0,
	      "pal dry: no position or normal beyond the bound, no list malformed, no triangle or seam different, no recipe wrong");
	if (dry.first[0])
		printf("  pal dry first: %s\n", dry.first);
	check(dry.max_ratio < 0.2 && dry.max_ang < 1e-5,
	      "pal dry: the differences are rounding, far inside the bound");
	printf("pal dry: %llu halves, %llu references (%llu vertices); largest position difference %g (%.3g of the bound), normal %g rad, %.3g px\n",
	       (unsigned long long)dry.halves, (unsigned long long)dry.refs,
	       (unsigned long long)dry.verts, dry.max_pos, dry.max_ratio,
	       dry.max_ang, dry.max_px);
	/* the lists decoded as GX reads them */
	static float blk[24 * 4096];
	{
		gxc_pal_compose(pal, f->pm, PNB, f->P, f->N, 0, blk);
		int ok_all = 1;
		uint32_t loads_seen = 0;

		for (uint32_t s = 0; s < pal->nsegs; ++s) {
			uint32_t nt, nl;
			static struct GxcPalTri tb[1024];

			ok_all &= gxc_pal_eval(pal, s, 1, blk, NULL, NULL, tb,
					       1024, &nt, &nl);
			loads_seen += nl;
			check(nt == pal->seg[s].ntri &&
				      (pal->seg[s].bytes[0] & 31u) == 0 &&
				      (((uintptr_t)pal->seg[s].list[0]) &
				       31u) == 0,
			      "pal: a list's triangles, 32-byte aligned and padded to 32");
		}
		check(ok_all && loads_seen == pal->loads,
		      "pal: every list decodes, its loads the build's");
	}
	/*
	 * the same mesh, one half (not mirrored): the keys are pass 0's,
	 * the second half is the first
	 */
	{
		struct GxcPal *q = NULL;

		check(gxc_pal_build(&f->m, &f->g, rest, 0, 1e-4f, 0, 0, &q) ==
				      GXC_PAL_OK &&
			      q,
		      "pal: built not mirrored");
		struct GxcPalDry d1;

		memset(&d1, 0, sizeof(d1));
		gxc_pal_dry(&f->m, &f->g, q, f->pm, PNB, f->P, f->N, 0.0f, &d1);
		check(d1.halves == 1 && d1.beyond_pos == 0 &&
			      d1.beyond_nrm == 0 && d1.tris_diff == 0 &&
			      d1.recipes_wrong == 0 && q->nslots < pal->nslots,
		      "pal: not mirrored, one half, fewer slots, the check clean");
		static float b0[24 * 4096], b1[24 * 4096];

		gxc_pal_compose(q, f->pm, PNB, f->P, f->N, 0, b0);
		gxc_pal_compose(q, f->pm, PNB, f->P, f->N, 1, b1);
		check(!memcmp(b0, b1, 96 * (size_t)q->nslots),
		      "pal: a mesh that is not mirrored has no second half: its block is the first's");
		gxc_pal_free(q);
		/* (the unlit lists made later are the eager ones' bytes) */
		check(gxc_pal_build(&f->m, &f->g, rest, 1, 1e-4f, 0, 0, &q) ==
				      GXC_PAL_OK &&
			      gxc_pal_add_unlit(q, &f->m, &f->g),
		      "pal: unlit lists added to a built palette");
		int same = 1;

		for (uint32_t s = 0; s < pal->nsegs; ++s)
			same &= pal->seg[s].bytes[1] == q->seg[s].bytes[1] &&
				(!pal->seg[s].list[1] ||
				 !memcmp(pal->seg[s].list[1], q->seg[s].list[1],
					 pal->seg[s].bytes[1]));
		check(same,
		      "pal: the lists made later are the lists made at the build, byte for byte");
		gxc_pal_free(q);
	}
	/*
	 * the composition's blend: the model is fmaf; the asm (on the Wii)
	 * is its bits
	 */
	{
		static float qa[24], qb[24], o[24];

		for (int i = 0; i < 24; ++i)
			qa[i] = (float)(prf() * 8 - 4),
			qb[i] = (float)(prf() * 8 - 4);
		const float wa = 0.3f, wb = 0.7f;

		gxc_pal_blend(o, qa, qb, wa, wb, 0);
		int same = 1;

		for (int i = 0; i < 24; ++i)
			same &= o[i] == fmaf(wb, qb[i], wa * qa[i]);
		check(same, "pal: the blend model is fmaf(wb, qb, wa * qa)");
		char why[160];

		check(gxc_pal_selftest(why, sizeof(why)) == 1,
		      "pal: the paired-single self-test (the model against itself off the Wii)");
	}
	/* mutations: each caught */
	{
		struct GxcPalSlot *tab =
			(struct GxcPalSlot *)malloc(pal->nslots * sizeof(*tab));
		memcpy(tab, pal->slot, pal->nslots * sizeof(*tab));
		struct GxcPalDry d;
		uint32_t nenv = 0;

		for (uint32_t s = 0; s < pal->nslots; ++s) {
			struct GxcPalSlot *sl = &pal->slot[s];

			if (sl->env && sl->wa != sl->wb) {
				float t = sl->wa;

				sl->wa = sl->wb;
				sl->wb = t;
				++nenv;
			}
		}
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(nenv > 5 && d.beyond_pos > 0 && d.recipes_wrong > 0,
		      "pal mutation: a weight swapped between a and b is caught");
		memcpy(pal->slot, tab, pal->nslots * sizeof(*tab));
		uint32_t dropped = 0;

		for (uint32_t s = 0; s < pal->nslots; ++s)
			if (pal->slot[s].axa && !pal->slot[s].inv) {
				pal->slot[s].axa = 0;
				++dropped;
			}
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(dropped > 5 && d.beyond_pos > 0 && d.recipes_wrong > 0,
		      "pal mutation: a mirror axis dropped is caught");
		memcpy(pal->slot, tab, pal->nslots * sizeof(*tab));
		for (uint32_t s = 0; s < pal->nslots; ++s)
			pal->slot[s].am = pal->slot[s].a,
			pal->slot[s].bm = pal->slot[s].b,
			pal->slot[s].axa = pal->slot[s].axb = 0;
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(d.beyond_pos > 0 && d.recipes_wrong > 0,
		      "pal mutation: the second half's block not re-pointed (the first half's recipes) is caught");
		memcpy(pal->slot, tab, pal->nslots * sizeof(*tab));
		uint32_t cleared = 0;

		for (uint32_t s = 0; s < pal->nslots; ++s) {
			cleared += pal->slot[s].inv;
			pal->slot[s].inv = 0;
		}
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(cleared > 3 && d.seams_diff > 0 && d.recipes_wrong > 0,
		      "pal mutation: the seam copy left out opens a seam, caught bit for bit");
		memcpy(pal->slot, tab, pal->nslots * sizeof(*tab));
		pal->slot[3].am ^= 3;
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(d.recipes_wrong > 0,
		      "pal mutation: a wrong mirror bone in a slot's recipe is caught");
		memcpy(pal->slot, tab, pal->nslots * sizeof(*tab));
		float s0[16];

		memcpy(s0, rest->inv + 16 * 3, 64);
		memcpy(rest->inv + 16 * 3, rest->inv + 16 * 4, 64);
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(d.beyond_pos > 0,
		      "pal mutation: a rest inverse of another bone is caught");
		memcpy(rest->inv + 16 * 3, s0, 64);
		uint8_t *l0 = pal->seg[0].list[0];
		const uint8_t keep = l0[4];

		l0[4] = 12;
		memset(&d, 0, sizeof(d));
		gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N, 0.0f,
			    &d);
		check(d.bad_lists > 0 || d.beyond_pos > 0,
		      "pal mutation: a load into the wrong register is caught");
		l0[4] = keep;
		{
			struct GxcProg g2 = f->g;
			struct GxcStep st2[8];

			memcpy(st2, f->steps, sizeof(st2));
			g2.steps = st2;
			/*
			 * (a strip of the same length read from one vertex on:
			 * the triangles are not the list's)
			 */
			st2[2].first += 1;
			memset(&d, 0, sizeof(d));
			gxc_pal_dry(&f->m, &g2, pal, f->pm, PNB, f->P, f->N,
				    0.0f, &d);
			check(d.tris_diff > 0,
			      "pal mutation: a strip not the stream's is caught by the triangle stream");
		}
		/*
		 * the normal matrix as an inverse transpose: the lists decoded
		 * with a block whose normals were so changed
		 */
		{
			gxc_pal_compose(pal, f->pm, PNB, f->P, f->N, 0, blk);
			static float sk[6 * PTOTAL];
			float box[6];

			gxc_skin(&f->m, f->pm, PNB, 0, sk, sk + 3 * PTOTAL,
				 box);
			struct PalNrm good = { sk + 3 * PTOTAL, f->N, 0, 0 },
				      bad = { sk + 3 * PTOTAL, f->N, 0, 0 };
			for (uint32_t s = 0; s < pal->nsegs; ++s)
				gxc_pal_eval(pal, s, 1, blk, pal_nrm_fn, &good,
					     NULL, 0, NULL, NULL);
			for (uint32_t s = 0; s < pal->nslots; ++s) {
				float *n = blk + 24 * s + 12;
				const double a = n[0], b = n[1], c = n[2],
					     dd = n[3], e = n[4], ff = n[5],
					     g = n[6], h = n[7], k = n[8];
				const double det = a * (e * k - ff * h) -
						   b * (dd * k - ff * g) +
						   c * (dd * h - e * g);
				const double I[9] = {
					e * k - ff * h, c * h - b * k,
					b * ff - c * e, ff * g - dd * k,
					a * k - c * g,	c * dd - a * ff,
					dd * h - e * g, b * g - a * h,
					a * e - b * dd
				};
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j)
						n[3 * i + j] =
							(float)(I[3 * j + i] /
								det);
			}
			for (uint32_t s = 0; s < pal->nsegs; ++s)
				gxc_pal_eval(pal, s, 1, blk, pal_nrm_fn, &bad,
					     NULL, 0, NULL, NULL);
			printf("  pal normals: right %g rad, inverse transpose %g rad (%u)\n",
			       good.worst, bad.worst, good.n);
			check(good.n > 300 && good.worst < 1e-5 &&
				      bad.worst > 1e-2,
			      "pal mutation: the normal matrix as an inverse transpose is far outside 2^-12 rad, the right one 1e-5");
		}
		free(tab);
	}
	gxc_pal_free(pal);
	gxc_pal_rest_free(rest);
}

/*
 * a mesh with a weight of 1 on one side (rigid), a weight of 0.5 on one side
 * (an envelope of one bone), and its slot keys
 */
static void test_pal_wdeg(void)
{
	struct PalFix *f = &g_pf;

	pr_state = 0x777u;
	pal_make(f, 1);
	struct GxcPalRest *rest = gxc_pal_rest_make(f->rest, PNB);
	struct GxcPal *pal = NULL;

	check(gxc_pal_build(&f->m, &f->g, rest, 1, 1e-4f, 0, 0, &pal) ==
		      GXC_PAL_OK,
	      "pal wdeg: built");
	uint32_t rigid_like = 0, one_bone_env = 0;

	for (uint32_t i = 0; pal && i < PNW; ++i) {
		const float *w = f->wgt + 14 * i;
		const uint16_t sl = pal->vslot[PNR + i];

		if (sl == 0xffff)
			continue;
		if ((w[3] == 1.0f && w[10] == 0.0f) ||
		    (w[3] == 0.0f && w[10] == 1.0f))
			rigid_like += !pal->slot[sl].env;
		if ((w[3] == 0.5f && w[10] == 0.0f))
			one_bone_env += pal->slot[sl].env &&
					pal->slot[sl].wb == 0.0f;
	}
	check(rigid_like > 0 && one_bone_env > 0,
	      "pal wdeg: a weight of 1 on one side is a rigid slot, 0.5 on one side an envelope");
	struct GxcPalDry d;

	memset(&d, 0, sizeof(d));
	check(pal &&
		      gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, f->P, f->N,
				  0.0f, &d) &&
		      d.beyond_pos == 0 && d.beyond_nrm == 0 &&
		      d.tris_diff == 0 && d.seams_diff == 0 &&
		      d.recipes_wrong == 0 && d.bad_lists == 0,
	      "pal wdeg: and the dry check is clean");
	/*
	 * a non-orthogonal position matrix (a scale 3 on x) and its
	 * inverse-transpose normal matrix
	 */
	{
		float P[12], N[9];

		memcpy(P, f->P, sizeof(P));
		for (int c = 0; c < 4; ++c)
			P[c] *= 3.0f;
		memcpy(N, f->N, sizeof(N));
		for (int c = 0; c < 3; ++c)
			N[c] /= 3.0f;
		memset(&d, 0, sizeof(d));
		check(pal &&
			      gxc_pal_dry(&f->m, &f->g, pal, f->pm, PNB, P, N,
					  0.0f, &d) &&
			      d.beyond_pos == 0 && d.beyond_nrm == 0 &&
			      d.max_ratio < 0.2,
		      "pal wdeg: a scaled position matrix and its normal matrix, the check clean");
	}
	gxc_pal_free(pal);
	gxc_pal_rest_free(rest);
}

/*
 * the palette skin drawn (runtime/portable/gfx_gx_palskin.h; xiwl's palette
 * draw, matrix arrays and the matrices' forget; the host's list player taking
 * the lists' indexed loads; wl/gxsoft) against the CPU path's skin drawn the
 * same way, and host/gxchars.c's palette path through the glue (the lever, the
 * eligibility, the fallback, the dry check)
 */
#include "gfx_gx_palskin.h"

enum {
	/*
	 * the mesh's object (the wrap's ecx) and the model's part that lists
	 * it, its skeleton's handle and Sk2
	 */
	MESHOBJ = 0xD3000,
	PART = 0xD3100,
	SKH = 0xD3200,
	SK2 = 0xD3300,
};
/* the skeleton's rest pose: a translation a bone (the test's Sk2) */
static float g_rest_t[NB][3];
static float g_swgt_saved[NW][14];

/*
 * the weighted vertices' second points made from their first through the rest
 * pose (Ra pA = Rb pB: the premise the palette needs; the mesh of the other
 * tests has them 0.02 apart)
 */
static void pk_rest_mesh(void)
{
	memcpy(g_swgt_saved, g_swgt, sizeof(g_swgt));
	for (int b = 0; b < NB; ++b)
		g_rest_t[b][0] = 0.11f * (float)(b % 3) - 0.1f,
		g_rest_t[b][1] = 0.07f * (float)(b % 4),
		g_rest_t[b][2] = -0.05f * (float)(b % 5);
	for (int i = 0; i < NW; ++i) {
		const int v = NR + i;
		const uint32_t a = g_remap[g_desc[v][0] & 0x7f] & 0xffu,
			       bb = g_remap[g_desc[v][1] & 0x7f] & 0xffu;
		float *s = g_swgt[i];

		for (int c = 0; c < 3; ++c) {
			const double pa = (double)s[c] / s[3],
				     pb = pa + g_rest_t[a][c] - g_rest_t[bb][c];
			s[7 + c] = (float)((double)s[10] * pb);
		}
	}
}

/*
 * the skeleton (rest records: no turn, the translation; every bone a root) and
 * the model's part listing the mesh
 */
static void pk_sk2(void)
{
	wr16(SK2 + 0x32, NB);
	for (int i = 0; i < NB; ++i) {
		const uint32_t rec = SK2 + 0x34u + 0x1eu * (uint32_t)i;

		wr8(rec, 0xff);
		wr8(rec + 1, 0);
		wrf32(rec + 2, 0.0f), wrf32(rec + 6, 0.0f),
			wrf32(rec + 10, 0.0f), wrf32(rec + 14, 1.0f);
		wrf32(rec + 0x12, g_rest_t[i][0]),
			wrf32(rec + 0x16, g_rest_t[i][1]),
			wrf32(rec + 0x1a, g_rest_t[i][2]);
	}
	wr32(MODEL + 0x44, PART), wr32(PART + 4, 0), wr32(PART + 0x20, MESHOBJ),
		wr32(MESHOBJ + 4, 0), wr32(PART + 0xc, SKH), wr32(SKH, SK2);
}

/*
 * the pictures' comparison: pixels whose bytes differ, the most a byte moves,
 * those that move more than one step (a coverage flip at an edge, the design's
 * 4.5) and the longest run of such pixels along a row
 */
struct PkDiff {
	uint32_t lit_a, lit_b, diff, big, run, worst;
};
static struct PkDiff pk_compare(const uint8_t *a, const uint8_t *b)
{
	struct PkDiff d;

	memset(&d, 0, sizeof(d));
	for (int y = 0; y < H; ++y) {
		uint32_t run = 0;

		for (int x = 0; x < (int)g_bw; ++x) {
			const uint8_t *p = a + 4 * ((int)g_bw * y + x);
			const uint8_t *q = b + 4 * ((int)g_bw * y + x);

			d.lit_a += (p[0] | p[1] | p[2]) != 0,
				d.lit_b += (q[0] | q[1] | q[2]) != 0;
			uint32_t m = 0;

			for (int c = 0; c < 4; ++c) {
				const uint32_t e =
					p[c] > q[c] ? (uint32_t)(p[c] - q[c]) :
						      (uint32_t)(q[c] - p[c]);
				m = e > m ? e : m;
			}
			d.diff += m != 0;
			d.worst = m > d.worst ? m : d.worst;
			if (m > 1)
				++d.big, ++run,
					d.run = run > d.run ? run : d.run;
			else
				run = 0;
		}
	}
	return d;
}
/*
 * the design's gate: a pixel differs by one step, or by
 * more only isolated at an edge (no run of four), few
 */
static int pk_within(const struct PkDiff *d)
{
	return d->run < 4 && d->big * 100u <= d->lit_a + 100u &&
	       d->diff * 50u <= d->lit_a + 50u;
}
static void pk_print(const char *what, const struct PkDiff *d)
{
	printf("palskin %s: %u pixels lit (today's %u), %u differ (%u by more than a step, the longest run %u), at most by %u\n",
	       what, d->lit_b, d->lit_a, d->diff, d->big, d->run, d->worst);
}

/*
 * the device on gxsoft, FFXI's character state on it (the old picture test's)
 */
static WlD3d8Device *pk_dev_open(void)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	static const float proj[16] = { 1.299f,
					0,
					0,
					0,
					0,
					1.732f,
					0,
					0,
					0,
					0,
					50.0f / 49.0f,
					1,
					0,
					0,
					-50.0f / 49.0f,
					0 };
	static WlGxSoftConfig soft;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, g_bw, H, 0.0f, 1.0f };

	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&dc, 0, sizeof(dc));
	dc.width = g_bw;
	dc.height = H;
	dc.anamorphic_w = g_bw > W ? W : 0; /* (16:9: anamorphic) */
	dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch,
	dc.mem.written = arena_written;
	(void)wl_d3d8_create(&dc, &dev);
	wl_d3d8_set_vbcache(dev, 256u);
	wl_d3d8_set_viewport(dev, &vp);
	character_state(dev);
	wl_d3d8_set_transform(dev, 0, ident);
	wl_d3d8_set_transform(dev, 1, proj);
	wl_d3d8_set_fvf(dev, 0x112u);
	return dev;
}
static void pk_dev_close(WlD3d8Device *dev)
{
	wl_d3d8_destroy(dev);
	wl_gxsoft_detach();
	wl_gx_shutdown();
}
/*
 * the device's state of a shape: 0 lit (the character's), 1 unlit with the
 * texture, 2 unlit with the factor alone (no coordinate read: the
 * silhouette's), 3 lit with no coordinate read
 */
static void pk_dev_shape(WlD3d8Device *dev, int shape)
{
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING,
				 shape == 0 || shape == 3);
	if (shape == 3) {
		wl_d3d8_set_texture(dev, 0, NULL);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP,
						5u);
		/* DIFFUSE (b_walk's prologue) */
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1,
						0u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP,
						2u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1,
						0u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						5u);
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
	} else if (shape == 2) {
		/* SELECTARG1 */
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP,
						2u);
		/* TFACTOR */
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1,
						3u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP,
						2u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1,
						3u);
		/* DISABLE */
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						1u);
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 0);
	} else {
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP,
						5u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1,
						2u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP,
						2u);
		wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1,
						2u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						5u);
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
	}
}

/*
 * the CPU path's group as gfx_gx.c's native_group_body draws it by index: one
 * external draw, each half's ops sent, the arrays re-pointed between the halves
 */
static int pk_old_group(WlD3d8Device *dev, const struct GfxNative *x)
{
	WlD3d8External e;

	memset(&e, 0, sizeof(e));
	e.position = x->pos;
	e.normal = x->nrm;
	e.texcoord = x->tex;
	e.position_stride = 12;
	e.normal_stride = 12;
	e.texcoord_stride = 8;
	if (x->box)
		e.box_known = true, memcpy(e.box_lo, x->box, 12),
		memcpy(e.box_hi, x->box + 3, 12);
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(dev, &e, &why)) {
		printf("palskin: today's group refused: %s\n",
		       wl_d3d8_ext_why_name(why));
		return 0;
	}
	for (uint32_t h = 0; h < (x->half ? 2u : 1u); ++h) {
		if (h) {
			WlD3d8External eh = e;

			eh.position = x->half->pos;
			eh.normal = x->half->nrm;
			(void)wl_d3d8_external_arrays(dev, &eh);
		}
		for (uint32_t i = 0; i < x->nops; ++i)
			wl_d3d8_external_send(dev, x->ops[i].prim + 1u,
					      x->idx + x->ops[i].first,
					      x->ops[i].count);
	}
	wl_d3d8_external_end(dev);
	return 1;
}

/*
 * the device's half alone: the guest mesh read into the cache's form, its
 * palette data built here, the callbacks the test's (the same core calls as
 * host/gxchars.c's)
 */
static struct {
	struct GxcMesh m;
	struct GxcProg g;
	struct GxcStep steps[3];
	struct GxcSeg segs[2];
	uint32_t idx[INDICES];
	struct GfxNativeOp ops[2][2];
	uint32_t nops[2];
	struct GxcPal *pal;
	struct GxcPalRest *rest;
	const float *bones; /* the actor's palette (D3D row-major) */
	uint32_t nb;
	float bk[2][24 * 512] __attribute__((aligned(32)));
	/* (the CPU path's arrays: pass, pos/nrm) */
	float sk[2][2][TOTAL * 3] __attribute__((aligned(32)));
	float box[2][6];
	uint32_t blocks_asked, skins;
	/*
	 * (a mutation of the test's own callback: every shape's list the lit
	 * one)
	 */
	int list_wrong;
	struct GfxPalStats st;
	struct GfxPalSkin gp;
} g_pk_t;

static const void *pkt_list(void *owner, uint32_t seg, uint32_t shape,
			    uint32_t *bytes, uint32_t *prims, uint32_t *refs)
{
	(void)owner;
	struct GxcPal *p = g_pk_t.pal;

	if (g_pk_t.list_wrong)
		shape = 0;
	if (seg >= p->nsegs || shape >= GXC_PAL_SHAPES ||
	    (!p->seg[seg].list[shape] &&
	     !gxc_pal_add_shape(p, &g_pk_t.m, &g_pk_t.g, (int)shape)))
		return NULL;
	*bytes = p->seg[seg].bytes[shape], *prims = p->seg[seg].nprim,
	*refs = p->seg[seg].nref;
	return p->seg[seg].list[shape];
}
static int pkt_blocks(void *owner, const float P[12], const float N[9], int lit,
		      const float *out[2])
{
	(void)owner;
	(void)lit;
	++g_pk_t.blocks_asked;
	for (int h = 0; h < 2; ++h) {
		gxc_pal_compose(g_pk_t.pal, g_pk_t.bones, g_pk_t.nb, P, N, h,
				g_pk_t.bk[h]);
		out[h] = g_pk_t.bk[h];
	}
	return 1;
}
static int pkt_skin(void *owner, struct GfxNative *h0, struct GfxNative *h1)
{
	(void)owner;
	++g_pk_t.skins;
	for (int pass = 0; pass < 2; ++pass) {
		gxc_skin(&g_pk_t.m, g_pk_t.bones, g_pk_t.nb, pass,
			 g_pk_t.sk[pass][0], g_pk_t.sk[pass][1],
			 g_pk_t.box[pass]);
		struct GfxNative *x = pass ? h1 : h0;

		if (x)
			x->pos = (const uint32_t *)(const void *)
					 g_pk_t.sk[pass][0],
			x->nrm = (const uint32_t *)(const void *)
					 g_pk_t.sk[pass][1],
			x->box = g_pk_t.box[pass], x->committed = NULL;
	}
	return 1;
}

/*
 * the mesh's groups as stage B gives them: segment 0 the two list draws,
 * segment 1 the strip
 */
static void pkt_make(void)
{
	struct GxcMesh *m = &g_pk_t.m;

	memset(m, 0, sizeof(*m));
	write_guest();
	check(gxc_build(m, RES, UVMEM, TOTAL * 8) == 1,
	      "palskin: the mesh read");
	for (int i = 0; i < INDICES; ++i)
		g_pk_t.idx[i] = g_idx[i];
	static const uint32_t D[3][4] = {
		{ 0, LIST_INDICES / 2, 4, 0 },
		{ LIST_INDICES / 2, LIST_INDICES / 2, 4, 0 },
		{ LIST_INDICES, STRIP_INDICES, 5, 1 }
	};
	memset(g_pk_t.nops, 0, sizeof(g_pk_t.nops));
	for (int k = 0; k < 3; ++k) {
		struct GxcStep *st = &g_pk_t.steps[k];

		memset(st, 0, sizeof(*st));
		st->kind = GXC_STEP_DRAW, st->prim = (uint8_t)D[k][2],
		st->first = D[k][0], st->count = D[k][1], st->seg = D[k][3];
		st->n = (uint16_t)(D[k][2] == 4 ? D[k][1] / 3 : D[k][1] - 2);
		uint32_t lo = 0xffffffffu, hi = 0;

		for (uint32_t i = 0; i < D[k][1]; ++i)
			lo = g_idx[D[k][0] + i] < lo ? g_idx[D[k][0] + i] : lo,
			hi = g_idx[D[k][0] + i] > hi ? g_idx[D[k][0] + i] : hi;
		struct GfxNativeOp *o =
			&g_pk_t.ops[D[k][3]][g_pk_t.nops[D[k][3]]++];

		o->prim = D[k][2], o->first = D[k][0], o->count = D[k][1],
		o->lo = lo, o->hi = hi;
	}
	struct GxcProg *g = &g_pk_t.g;

	memset(g, 0, sizeof(*g));
	g->steps = g_pk_t.steps, g->nsteps = 3, g->idx = g_pk_t.idx,
	g->nidx = INDICES, g->segs = g_pk_t.segs, g->nsegs = 2, g->serial = 1;
	float rest[NB * 16];

	memset(rest, 0, sizeof(rest));
	for (int b = 0; b < NB; ++b) {
		float *r = rest + 16 * b;

		r[0] = r[5] = r[10] = r[15] = 1.0f;
		r[12] = g_rest_t[b][0], r[13] = g_rest_t[b][1],
		r[14] = g_rest_t[b][2];
	}
	g_pk_t.rest = gxc_pal_rest_make(rest, NB);
	g_pk_t.pal = NULL;
	const int rc = gxc_pal_build(m, g, g_pk_t.rest, 1, 1e-4f,
				     7u /* (WL_GX_LIST_FORMAT) */, 0,
				     &g_pk_t.pal);
	check(rc == GXC_PAL_OK && g_pk_t.pal && g_pk_t.pal->vat == 7,
	      "palskin: the mesh's palette data built (the rest pose binds it), its lists in the direct layer's format");
	g_pk_t.gp.pos = (const uint32_t *)(const void *)g_pk_t.pal->pos,
	g_pk_t.gp.nrm = (const uint32_t *)(const void *)g_pk_t.pal->nrm;
	g_pk_t.gp.owner = &g_pk_t, g_pk_t.gp.list = pkt_list,
	g_pk_t.gp.blocks = pkt_blocks, g_pk_t.gp.skin = pkt_skin,
	g_pk_t.gp.st = &g_pk_t.st;
}

enum PkHow {
	/* the CPU path's arrays (gxc_skin) drawn as the CPU path's groups */
	PK_TODAY = 0,
	PK_PALETTE, /* the palette's (gfx_gx_palskin.h) */
	/*
	 * the palette's group left (a point light said), drawn from the skin it
	 * asks for
	 */
	PK_FALLBACK,
	/*
	 * the palette's, what it leaves drawn from the skin it asks for (as
	 * native_group_body does)
	 */
	PK_ANY
};

/*
 * three frames of the mesh's two groups (both halves) at a turning world, then
 * a second actor (its bones moved 2.5 along x) drawn the CPU path under the
 * same world: its picture shows a matrix left behind by the palette's lists
 */
static float g_pk_bones2[NB * 16];
static int pkt_frames(enum PkHow how, int shape, uint8_t *out, uint32_t *calls)
{
	WlD3d8Device *dev = pk_dev_open();

	pk_dev_shape(dev, shape);
	static float bones[NB * 16];

	gxc_palette(PAL, NB, bones);
	memcpy(g_pk_bones2, bones, sizeof(bones));
	for (int b = 0; b < NB; ++b)
		g_pk_bones2[16 * b + 12] += 2.5f;
	g_pk_t.bones = bones;
	g_pk_t.nb = NB;
	int ok = 1;
	const WlGxDirectStats *st0 = &wl_host_gx_direct()->stats;
	const uint32_t calls0 = st0->list_calls;

	for (int f = 0; f < 3 && ok; ++f) {
		const float a = 0.2f + 0.05f * (float)f, ca = cosf(a),
			    sa = sinf(a);
		const float world[16] = { ca, 0, -sa, 0, 0,	1,    0,    0,
					  sa, 0, ca,  0, -1.2f, 0.1f, 5.0f, 1 };
		wl_d3d8_set_transform(dev, 6, world);
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int seg = 0; seg < 2 && ok; ++seg) {
			struct GfxNative x[2];

			memset(x, 0, sizeof(x));
			x[0].tex = g_pk_t.m.tex, x[0].nverts = TOTAL,
			x[0].nops = g_pk_t.nops[seg],
			x[0].ops = g_pk_t.ops[seg], x[0].idx = g_pk_t.idx;
			x[0].half = &x[1], x[1].tex = g_pk_t.m.tex,
			x[1].nverts = TOTAL;
			if (how == PK_TODAY) {
				g_pk_t.bones = bones;
				pkt_skin(NULL, &x[0], &x[1]);
				ok &= pk_old_group(dev, &x[0]);
				continue;
			}
			x[0].pos = x[1].pos = g_pk_t.gp.pos,
			x[0].nrm = x[1].nrm = g_pk_t.gp.nrm,
			x[0].pal = x[1].pal = &g_pk_t.gp,
			x[0].pal_seg = (uint32_t)seg;
			struct GfxNative sk[2];
			int skinned = 0;
			const unsigned int left =
				palskin_group(dev, &x[0], how == PK_FALLBACK, 1,
					      sk, &skinned, NULL);
			if (how == PK_PALETTE)
				ok &= left == 0;
			else if (how == PK_ANY)
				ok &= !left || (skinned && !sk[0].pal &&
						pk_old_group(dev, &sk[0]));
			else
				ok &= left == 3 && skinned &&
				      sk[0].half == &sk[1] && !sk[0].pal &&
				      pk_old_group(dev, &sk[0]);
		}
		/*
		 * the second actor, the CPU path, the same world (so the same
		 * position and normal matrices the palette's draws began with)
		 */
		for (int seg = 0; seg < 2 && ok; ++seg) {
			struct GfxNative x[2];

			memset(x, 0, sizeof(x));
			x[0].tex = g_pk_t.m.tex, x[0].nverts = TOTAL,
			x[0].nops = g_pk_t.nops[seg],
			x[0].ops = g_pk_t.ops[seg], x[0].idx = g_pk_t.idx;
			x[0].half = &x[1], x[1].tex = g_pk_t.m.tex,
			x[1].nverts = TOTAL;
			g_pk_t.bones = g_pk_bones2;
			pkt_skin(NULL, &x[0], &x[1]);
			g_pk_t.bones = bones;
			ok &= pk_old_group(dev, &x[0]);
		}
		wl_d3d8_present(dev);
		(void)wl_d3d8_read_frame(dev, out, g_bw, H);
		frame_log(g_bw > W ? "gxchars_pk_wide" : "gxchars_pk", out,
			  g_bw, H);
	}
	*calls = wl_host_gx_direct()->stats.list_calls - calls0;
	WlD3d8DrawStats ds;

	wl_d3d8_draw_stats(dev, &ds);
	if (ds.ff_cpu_draws)
		printf("palskin: the processor lit %u draws\n",
		       (unsigned int)ds.ff_cpu_draws),
			ok = 0;
	if (how == PK_ANY && shape == 3)
		check(ds.ext_refused[WL_D3D8_EXT_PALETTE] == 6,
		      "palskin: all six refused begins reach the palette counter");
	pk_dev_close(dev);
	return ok;
}

static void test_palskin_draw(void)
{
	static uint8_t ref[3][WW * H * 4], pic[WW * H * 4];
	static const char *const SHAPE[3] = { "lit", "unlit",
					      "unlit, the factor alone" };
	pkt_make();
	if (!g_pk_t.pal)
		return;
	for (int shape = 0; shape < 3; ++shape) {
		uint32_t calls = 0;

		check(pkt_frames(PK_TODAY, shape, ref[shape], &calls),
		      "palskin: today's frames drawn");
		memset(&g_pk_t.st, 0, sizeof(g_pk_t.st));
		const uint32_t loads0 = wl_host_gx_direct()->stats.matrix_loads;
		const int ok = pkt_frames(PK_PALETTE, shape, pic, &calls);
		const uint32_t loads =
			wl_host_gx_direct()->stats.matrix_loads - loads0;
		char what[200];

		snprintf(
			what, sizeof(what),
			"palskin %s: every group drawn by the palette, a list call a half (12 in three frames)",
			SHAPE[shape]);
		check(ok && calls == 12 && g_pk_t.st.groups == 6 &&
			      g_pk_t.st.halves == 12,
		      what);
		uint32_t want_loads = 0;

		for (uint32_t s = 0; s < g_pk_t.pal->nsegs; ++s)
			want_loads += g_pk_t.pal->seg[s].loads;
		/*
		 * (a lit list loads a normal matrix with each position matrix)
		 */
		want_loads *= shape == 0 ? 2u : 1u;
		snprintf(
			what, sizeof(what),
			"palskin %s: the host's list player took the lists' indexed loads (%u, want %u)",
			SHAPE[shape], loads, 6 * want_loads);
		check(loads == 6 * want_loads, what);
		struct PkDiff d = pk_compare(ref[shape], pic);

		pk_print(SHAPE[shape], &d);
		snprintf(
			what, sizeof(what),
			"palskin %s: the picture today's within the design's bound (a step, or isolated edge pixels)",
			SHAPE[shape]);
		check(d.lit_a > 3000 && pk_within(&d), what);
		/*
		 * the fallback: the group left, drawn from the CPU path's
		 * arrays the skin makes: the CPU path's picture, byte for byte
		 */
		const uint32_t skins0 = g_pk_t.skins;

		check(pkt_frames(PK_FALLBACK, shape, pic, &calls) &&
			      g_pk_t.skins > skins0 &&
			      g_pk_t.st.fell[GFX_PAL_FELL_POINT] == 6,
		      "palskin: a group left to the old way (a point light) asks for today's arrays and draws them");
		d = pk_compare(ref[shape], pic);
		check(d.diff == 0,
		      "palskin: the fallback's picture today's, byte for byte");
	}
	/*
	 * a lit draw that reads no coordinate (stage 0 the diffuse, no
	 * texture): the lit lists send coordinate 0's index, which that draw's
	 * vertex does not hold, so begin must not take it as the lit shape;
	 * whatever the palette does with it, the picture is the CPU path's and
	 * the host's list player parsed nothing wrong
	 */
	{
		static uint8_t ref3[WW * H * 4];
		uint32_t calls = 0;

		check(pkt_frames(PK_TODAY, 3, ref3, &calls),
		      "palskin lit, no coordinate: today's frames drawn");
		memset(&g_pk_t.st, 0, sizeof(g_pk_t.st));
		const uint32_t failed0 =
			wl_host_gx_direct()->stats.lists_failed;
		const int ok = pkt_frames(PK_ANY, 3, pic, &calls);
		const uint32_t failed =
			wl_host_gx_direct()->stats.lists_failed - failed0;
		const struct PkDiff d = pk_compare(ref3, pic);

		pk_print("lit, no coordinate", &d);
		printf("palskin lit, no coordinate: %u groups by the palette, %u left at begin, %u lists the player refused\n",
		       (unsigned int)g_pk_t.st.groups,
		       (unsigned int)g_pk_t.st.fell[GFX_PAL_FELL_BEGIN],
		       failed);
		check(ok && d.lit_a > 3000 && d.diff == 0 && failed == 0 &&
			      g_pk_t.st.fell[GFX_PAL_FELL_BEGIN] == 6 &&
			      g_pk_t.st.groups == 0,
		      "palskin lit, no coordinate: refused by begin (no list shape holds it), drawn the old way: today's picture byte for byte");
	}
	/*
	 * mutations: each makes the picture leave the bound (the lit shape,
	 * where every matrix and normal shows)
	 */
	static const struct {
		uint32_t pal, dev;
		int list_wrong;
		const char *what;
	} MUT[] = {
		{ 1, 0, 0,
		  "the second half drawn with the first half's block" },
		{ 2, 0, 0,
		  "the normal matrices' array at the position matrices" },
		{ 4, 0, 0,
		  "the blocks composed with the identity normal matrix" },
		{ 8, 0, 0, "the second half's matrix arrays not set" },
		{ 0, 1, 0,
		  "the matrices' beliefs not forgotten after a palette draw" },
		{ 0, 2, 0,
		  "the lighting's normal matrix believed after a palette draw" },
		{ 0, 0, 1, "an unlit draw given the lit shape's list" }
	};
	for (unsigned int k = 0; k < ARRAY_SIZE(MUT); ++k) {
		const int shape = MUT[k].list_wrong ? 1 : 0;

		palskin_mutation = MUT[k].pal,
		wl_d3d8_pal_mutation = MUT[k].dev,
		g_pk_t.list_wrong = MUT[k].list_wrong;
		uint32_t calls = 0;
		const int ok = pkt_frames(PK_PALETTE, shape, pic, &calls);

		palskin_mutation = 0, wl_d3d8_pal_mutation = 0,
		g_pk_t.list_wrong = 0;
		const struct PkDiff d = pk_compare(ref[shape], pic);
		char what[200];

		snprintf(
			what, sizeof(what),
			"palskin mutation caught by the picture: %s (%u pixels differ, %u by more than a step)",
			MUT[k].what, d.diff, d.big);
		printf("palskin mutation: %s: %s, %u pixels differ, %u by more than a step\n",
		       MUT[k].what, ok ? "drawn" : "refused", d.diff, d.big);
		check(ok && !pk_within(&d), what);
	}
	gxc_pal_free(g_pk_t.pal);
	g_pk_t.pal = NULL;
	gxc_pal_rest_free(g_pk_t.rest);
	g_pk_t.rest = NULL;
	gxc_free(&g_pk_t.m, NULL);
}

/*
 * the glue: host/gxchars.c's palette path, the stage B walk and the lever,
 * the back end stood in for by the device on gxsoft (d3d8_native_group above
 * draws each group there while g_pk_dev is set)
 */
/* (the groups given a point light: the palette leaves them) */
static int g_pk_point;
static uint32_t g_pk_groups, g_pk_pal_groups, g_pk_sil_groups;
static int pk_group(const struct GfxNative *gr, uint32_t draws, uint32_t verts)
{
	(void)draws;
	(void)verts;
	++g_pk_groups;
	if (g_sil_in) {
		/* the silhouette's draws: unlit, the factor alone */
		++g_pk_sil_groups;
		pk_dev_shape(g_pk_dev, 2);
	} else {
		pk_dev_shape(g_pk_dev, 0);
	}
	if (gr->pal) {
		struct GfxNative sk[2];
		int skinned = 0;
		const unsigned int left = palskin_group(
			g_pk_dev, gr, g_pk_point, 1, sk, &skinned, NULL);
		if (!left)
			return ++g_pk_pal_groups, 1;
		if (!skinned)
			return 1;
		if (left == 2u)
			sk[0].half = NULL;
		return pk_old_group(g_pk_dev, &sk[0]);
	}
	return pk_old_group(g_pk_dev, gr);
}

static void pk_pre(void)
{
	pk_sk2();
	/*
	 * (the texture's texels, as character_state wrote them: write_guest
	 * cleared them)
	 */
	for (uint32_t k = 0; k < 16; ++k)
		wr32(TEX + 4 * k,
		     0xFF000000u | (k * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
	/*
	 * (light 1 a directional one: a point light leaves the mesh to the
	 * processor's skin)
	 */
	const uint32_t l = FFXI_SCENE_ACTOR_LIGHTS + 0x68;

	wr32(l, 3), wrf32(l + 0x40, 0.2f), wrf32(l + 0x44, -0.5f),
		wrf32(l + 0x48, 0.8f);
}

/*
 * one mesh draw through the glue, as one_way's, the wrap's ecx the mesh's
 * object (its skeleton found through the model's part)
 */
static int pk_one(Guest *g, void (*pre)(void), uint32_t pal)
{
	b_guest();
	(pre ? pre : pk_pre)();
	g_sil_begin_n = g_sil_end_n = g_sil_clears = g_sil_bad_args = g_sil_in =
		0;
	g_windowed = 0;
	memset(g, 0, sizeof(*g));
	g->esp = STACK;
	g->ecx = MESHOBJ;
	g_model_on = 1;
	g_model_res = RES;
	wr8(FFXI_SCENE_SKIN_FORCE, 1);
	wr8(MODEL + 0xb8, 0);
	const int r = gxchars_mesh_draw(g, RES, MODEL, pal, NB);

	g_model_on = 0;
	return r == 1 && g->esp == STACK + 4 + 0x18;
}

/*
 * frames of the mesh drawn through the glue (gxchars_mesh_draw, the walk, the
 * groups drawn on the device), the world fixed; the last frame's picture into
 * out; two: a second actor of other bones (PAL_OTHER, its bones moved 0.75
 * along x) after it in each
 */
static int pk_glue_frames2(int frames, uint8_t *out, void (*pre)(void), int two)
{
	Guest g;
	int ok = 1;

	g_pk_dev = pk_dev_open();
	static const float world[16] = { 0.968912f, 0,	  -0.247404f, 0,
					 0,	    1,	  0,	      0,
					 0.247404f, 0,	  0.968912f,  0,
					 0.0f,	    0.1f, 4.0f,	      1 };
	wl_d3d8_set_transform(g_pk_dev, 6, world);
	for (int f = 0; f < frames && ok; ++f) {
		wl_d3d8_clear(g_pk_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		g_now += 40000000ull; /* (25 frames a second) */
		g_gpu_retired = g_gpu_frame;
		next_frame();
		ok &= pk_one(&g, pre, PAL);
		if (two) {
			for (int b = 0; b < NB; ++b)
				for (int c = 0; c < 16; ++c)
					wrf32(PAL_OTHER + 64 * b + 4 * c,
					      g_bone[b][c] +
						      (c == 12 ? 0.75f : 0.0f));
			memset(&g, 0, sizeof(g));
			g.esp = STACK;
			g.ecx = MESHOBJ;
			g_model_on = 1;
			g_model_res = RES;
			wr8(FFXI_SCENE_SKIN_FORCE, 1);
			wr8(MODEL + 0xb8, 0);
			ok &= gxchars_mesh_draw(&g, RES, MODEL, PAL_OTHER,
						NB) == 1;
			g_model_on = 0;
		}
		wl_d3d8_present(g_pk_dev);
		(void)wl_d3d8_read_frame(g_pk_dev, out, g_bw, H);
		frame_log(g_bw > W ? "gxchars_pkg_wide" : "gxchars_pkg", out,
			  g_bw, H);
	}
	pk_dev_close(g_pk_dev);
	g_pk_dev = NULL;
	return ok;
}
static int pk_glue_frames(int frames, uint8_t *out, void (*pre)(void))
{
	return pk_glue_frames2(frames, out, pre, 0);
}

/* a number after `key` in the [palskin] window line (-1: none) */
static double pk_log_f(const char *key)
{
	/* (the last window's line) */
	const char *l = NULL;

	for (const char *q = g_log; (q = strstr(q, "[palskin] o")) != NULL; ++q)
		if (!strncmp(q, "[palskin] on:", 13) ||
		    !strncmp(q, "[palskin] off:", 14))
			l = q;
	const char *e = l ? strchr(l, '\n') : NULL;
	const char *p = l ? strstr(l, key) : NULL;

	return p && (!e || p < e) ? strtod(p + strlen(key), NULL) : -1.0;
}
static long pk_log_num(const char *key)
{
	return (long)pk_log_f(key);
}

static void pk_env_pre(void)
{
	pk_pre();
	wr8(DEV + 0x921, 1);
}
static void pk_point_pre(void)
{
	pk_pre();
	wr32(FFXI_SCENE_ACTOR_LIGHTS + 0x68, 1);
}
static void pk_order_pre(void)
{
	pk_pre();
	g_sim.rs[27] = 1;
}
static void pk_skel_pre(void)
{
	pk_pre();
	wrf32(SK2 + 0x34 + 0x12, g_rest_t[0][0] + 0.5f);
}
static void pk_sil_pre(void)
{
	pk_pre();
	sil_gate_open();
}

static void test_palskin_glue(void)
{
	static uint8_t ref[WW * H * 4], pic[WW * H * 4];

	setenv("FFXI_GX_CHARS", "2", 1), setenv("FFXI_GX_CHARS_LOG", "1", 1),
		setenv("FFXI_GX_PALSKIN", "1", 1);
	setenv("FFXI_GX_PALSKIN_LOG", "1", 1);
	unsetenv("FFXI_GX_CHARS_SIL");
	unsetenv("FFXI_GX_PALSKIN_DRY");
	g_envcfg = 0;
	g_log[0] = 0;
	gxchars_setup(1);
	check(strstr(g_log, "[palskin] armed") != NULL &&
		      gxchars_palskin_get() == 1,
	      "palskin glue: armed and on by FFXI_GX_PALSKIN=1");
	/* the CPU path's: the lever 0 */
	check(gxchars_palskin_set(0) == 0 && gxchars_palskin_get() == 0,
	      "palskin glue: the lever sets it off");
	g_pk_groups = g_pk_pal_groups = 0;
	check(pk_glue_frames(4, ref, NULL),
	      "palskin glue: today's frames walked");
	check(g_pk_groups > 0 && g_pk_pal_groups == 0,
	      "palskin glue: off, no group by the palette");
	/* on: the same frames by the palette */
	check(gxchars_palskin_set(1) == 0,
	      "palskin glue: the lever sets it on");
	g_pk_groups = g_pk_pal_groups = 0;
	g_log[0] = 0;
	check(pk_glue_frames(60, pic, NULL),
	      "palskin glue: the palette's frames walked");
	const uint32_t groups = g_pk_groups;

	check(groups > 0 && g_pk_pal_groups == groups,
	      "palskin glue: every group drawn by the palette");
	struct PkDiff d = pk_compare(ref, pic);

	pk_print("through the glue", &d);
	check(d.lit_a > 1000 && pk_within(&d),
	      "palskin glue: the picture today's within the design's bound");
	check(strstr(g_log, "[palskin] on:") != NULL &&
		      pk_log_f("by the palette ") > 0.5 &&
		      pk_log_f("a frame (") > 1.5,
	      "palskin glue: the [palskin] line, the mesh by the palette");
	{
		const char *l = strstr(g_log, "[palskin] on:");
		const char *p = l ? strstr(l, "by the palette ") : NULL;
		const char *q = p ? strchr(p, '(') : NULL;

		check(q && strtod(q + 1, NULL) > 99.0,
		      "palskin glue: every mesh half by the palette (the line's share)");
	}
	check(pk_log_num("built ") == 1 &&
		      pk_log_f("halves left: lever ") == 0 &&
		      pk_log_f("groups by the palette ") > 5.5,
	      "palskin glue: the mesh's data built once, six groups a frame by the palette, nothing left");
	/*
	 * the meshes left, each the CPU path (the CPU path's picture byte for
	 * byte) and counted
	 */
	static const struct {
		void (*pre)(void);
		const char *key;
		const char *what;
	} LEFT[] = {
		{ pk_env_pre, "env ",
		  "an environment or reflection material (dev+0x921 1)" },
		{ pk_point_pre, "point ", "a point light among the actor's" },
		{ pk_order_pre, "order ", "the order shown (blending)" },
		{ pk_skel_pre, "skeleton ", "another skeleton's rest records" }
	};
	for (unsigned int k = 0; k < ARRAY_SIZE(LEFT); ++k) {
		g_pk_groups = g_pk_pal_groups = 0;
		g_log[0] = 0;
		int ok = pk_glue_frames(60, pic, LEFT[k].pre);
		char what[200];
		const char *p = strstr(g_log, "halves left: ");
		const char *q = p ? strstr(p, LEFT[k].key) : NULL;
		const long n = q ? strtol(q + strlen(LEFT[k].key), NULL, 10) :
				   -1;
		d = pk_compare(ref, pic);
		snprintf(
			what, sizeof(what),
			"palskin glue: %s: the mesh skinned as today (%ld halves counted, %u palette groups)",
			LEFT[k].what, n, g_pk_pal_groups);
		/*
		 * (the walk's state is the test's stand-in's, not the device's:
		 * the picture is the CPU path's whatever the reason)
		 */
		check(ok && n > 0 && g_pk_pal_groups == 0 && d.diff == 0, what);
	}
	/*
	 * the fallback within a draw: every group given a point light by the
	 * device: the CPU path's arrays made then, the CPU path's picture
	 */
	g_pk_point = 1;
	g_pk_groups = g_pk_pal_groups = 0;
	g_log[0] = 0;
	check(pk_glue_frames(60, pic, NULL),
	      "palskin glue: the fallback's frames walked");
	g_pk_point = 0;
	d = pk_compare(ref, pic);
	check(d.diff == 0 && g_pk_pal_groups == 0 &&
		      pk_log_f("meshes skinned for them ") > 0.5 &&
		      pk_log_f("left to the old way: point ") > 0.5,
	      "palskin glue: groups the device would not take, drawn from today's arrays made for them: today's picture, byte for byte");
	/*
	 * the dry check on the blocks GX reads (every mesh draw), and its
	 * mutations
	 */
	setenv("FFXI_GX_PALSKIN_DRY", "1", 1);
	gxchars_setup(1);
	g_log[0] = 0;
	check(pk_glue_frames(60, pic, NULL),
	      "palskin glue: the dry check's frames walked");
	{
		const char *p = strstr(g_log, "[palskin] dry:");
		const long refs =
			p ? strtol(strstr(p, "vertex references ") + 18, NULL,
				   10) :
			    -1;
		const char *b = p ? strstr(p, "beyond the bound: positions ") :
				    NULL;
		const long bp = b ? strtol(b + 28, NULL, 10) : -1;
		const char *t = p ? strstr(p, "triangles different ") : NULL;
		const long td = t ? strtol(t + 20, NULL, 10) : -1;

		printf("palskin glue dry: %.300s\n", p ? p : "(no line)");
		check(p && refs > 1000 && bp == 0 && td == 0 &&
			      strstr(p, "normals 0;") &&
			      strstr(p, "seams different 0") &&
			      strstr(p, "lists malformed 0"),
		      "palskin glue dry: every vertex the lists reference within the bound, triangles and seams the same");
	}
	{
		/*
		 * (two actors of other bones a frame, the same matrices: each
		 * actor's terms its own, an actor's meshes sharing theirs)
		 */
		gxchars_setup(1);
		g_log[0] = 0;
		check(pk_glue_frames2(60, pic, NULL, 1),
		      "palskin glue: two actors a frame walked");
		const char *p = strstr(g_log, "[palskin] dry:");
		const char *b = p ? strstr(p, "beyond the bound: positions ") :
				    NULL;
		check(b && strtol(b + 28, NULL, 10) == 0 &&
			      strstr(p, "normals 0;"),
		      "palskin glue dry: two actors of the same matrices, each within the bound");
	}
	static const struct {
		uint32_t bit;
		int two;
		const char *what;
	} MUT[] = {
		{ 1, 0,
		  "the second half composed with the first half's recipes" },
		{ 2, 1, "an actor's bones' terms kept for the next actor" },
		{ 4, 0, "every group given the first segment's list" },
		{ 8, 0, "the fallback's arrays the first half's for both" }
	};
	for (unsigned int k = 0; k < ARRAY_SIZE(MUT); ++k) {
		gxchars_palskin_mutation = MUT[k].bit;
		gxchars_setup(1);
		g_log[0] = 0;
		if (MUT[k].bit == 8)
			g_pk_point = 1;
		const int ok = pk_glue_frames2(60, pic, NULL, MUT[k].two);

		g_pk_point = 0;
		gxchars_palskin_mutation = 0;
		const char *p = strstr(g_log, "[palskin] dry:");
		const char *b = p ? strstr(p, "beyond the bound: positions ") :
				    NULL;
		const long bp = b ? strtol(b + 28, NULL, 10) : -1;

		d = pk_compare(ref, pic);
		char what[200];

		snprintf(
			what, sizeof(what),
			"palskin glue mutation caught: %s (dry: %ld positions beyond; picture: %u pixels by more than a step)",
			MUT[k].what, bp, d.big);
		printf("palskin glue mutation: %s: dry %ld positions beyond the bound, picture %u pixels by more than a step\n",
		       MUT[k].what, bp, d.big);
		/*
		 * (the fallback's is the CPU path's arrays and the segment's
		 * list the right list's bytes, which the dry check does not
		 * see: their pictures show them; the others the dry check sees)
		 */
		check(ok && (MUT[k].bit >= 4 ? !pk_within(&d) : bp > 0), what);
	}
	unsetenv("FFXI_GX_PALSKIN_DRY");
	/*
	 * the silhouette: its groups unlit, their lists the position-only shape
	 * made at its first ask
	 */
	setenv("FFXI_GX_CHARS_SIL", "1", 1);
	gxchars_setup(1);
	g_pk_groups = g_pk_pal_groups = g_pk_sil_groups = 0;
	g_log[0] = 0;
	check(pk_glue_frames(60, pic, pk_sil_pre),
	      "palskin glue: the silhouette's frames walked");
	check(g_pk_sil_groups > 0 && g_pk_pal_groups == g_pk_groups &&
		      pk_log_num("unlit shapes ") == 1,
	      "palskin glue: the silhouette's groups drawn by the palette too, its lists made once at their first ask");
	unsetenv("FFXI_GX_CHARS_SIL");
	/*
	 * no memory for a mesh draw's arrays: the CPU path's path leaves the
	 * mesh to the game, its skin forced, and the mesh is drawn; so must the
	 * palette's, not walk the mesh and then drop its groups for want of
	 * their blocks (and of the fallback's arrays)
	 */
	{
		static const float world[16] = {
			0.968912f, 0, -0.247404f, 0, 0,	   1,	 0,    0,
			0.247404f, 0, 0.968912f,  0, 0.0f, 0.1f, 4.0f, 1
		};
		/*
		 * (a ring too small for a half's blocks: every take from the
		 * heap)
		 */
		setenv("FFXI_GX_CHARS_RING_KB", "1", 1);
		gxchars_setup(1);
		g_pk_dev = pk_dev_open();
		wl_d3d8_set_transform(g_pk_dev, 6, world);
		Guest g;
		int ok = 1, r[2] = { -1, -1 }, calls[2] = { -1, -1 },
		    sf[2] = { -1, -1 };
		g_pk_groups = g_pk_pal_groups = 0;
		for (int f = 0; f < 3; ++f) {
			g_now += 40000000ull;
			g_gpu_retired = g_gpu_frame;
			next_frame();
			/*
			 * (the palette's data built, its blocks from the heap
			 * while it gives them)
			 */
			ok &= pk_one(&g, NULL, PAL);
		}
		ok &= g_pk_pal_groups > 0;
		for (int on = 0; on < 2; ++on) {
			ok &= gxchars_palskin_set(on) == 0;
			g_now += 40000000ull;
			g_gpu_retired = g_gpu_frame;
			next_frame();
			b_guest();
			pk_pre();
			memset(&g, 0, sizeof(g));
			g.esp = STACK;
			g.ecx = MESHOBJ;
			g_model_on = 1;
			g_model_res = RES;
			/* (a level-of-detail frame: left, its skin forced) */
			wr8(FFXI_SCENE_SKIN_FORCE, 0);
			wr8(MODEL + 0xb8, 1);
			memset(&g_game, 0, sizeof(g_game));
			gxc_alloc32_fail_above = 1000;
			r[on] = gxchars_mesh_draw(&g, RES, MODEL, PAL, NB);
			gxc_alloc32_fail_above = 0;
			g_model_on = 0;
			calls[on] = g_game.calls;
			sf[on] = g_game.sf;
		}
		pk_dev_close(g_pk_dev);
		g_pk_dev = NULL;
		unsetenv("FFXI_GX_CHARS_RING_KB");
		printf("palskin no memory: lever off: %d, the game's draws %d (skin forced %d); on: %d, the game's draws %d (skin forced %d)\n",
		       r[0], calls[0], sf[0], r[1], calls[1], sf[1]);
		check(ok && r[0] == 1 && calls[0] == 1 && sf[0] == 1,
		      "palskin no memory: off, the mesh left to the game's forced skin (today's)");
		check(r[1] == r[0] && calls[1] == calls[0] && sf[1] == sf[0],
		      "palskin no memory: on, the mesh left to the game's forced skin as today's, not walked and dropped");
	}
	/* not armed: the lever refused */
	unsetenv("FFXI_GX_PALSKIN");
	unsetenv("FFXI_GX_PALSKIN_LOG");
	gxchars_setup(1);
	check(gxchars_palskin_set(1) == -1 && gxchars_palskin_get() == 0,
	      "palskin glue: not armed, the lever refused");
	unsetenv("FFXI_GX_CHARS");
	unsetenv("FFXI_GX_CHARS_LOG");
	g_envcfg = 1;
}

static void test_palskin(void)
{
	pk_rest_mesh();
	test_palskin_draw();
	test_palskin_glue();
	memcpy(g_swgt, g_swgt_saved, sizeof(g_swgt));
	write_guest();
}

int main(void)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	if (xi_wii_wide())
		g_bw = WW,
		printf("gxchars-test: 16:9, a %ux%u back buffer drawn anamorphic into %u columns\n",
		       (unsigned int)WW, (unsigned int)H, (unsigned int)W);
	make_bones();
	make_mesh();
	write_guest();
	test_build_and_skin();
	write_guest();
	test_cache();
	test_cache_more();
	test_glue();
	test_stage_b();
	test_stage_b_sil();
	test_picture();
	test_g1count();
	test_g1count2();
	test_pal_bytes();
	test_pal();
	test_pal_wdeg();
	test_palskin();
	printf("gxchars-test: %d checks, %d failed\n", g_checks, g_fails);
	if (g_fails)
		return 1;
	printf("gxchars-test: %d checks passed\n", g_checks);
	return 0;
}
