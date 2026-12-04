/*
 * The scene renderer's sun and moon shadows, the part with no graphics API in
 * it, shared by gfx_scene_d3d12.inc and gfx_scene_d3d11.inc. It follows
 * gfx_metal.m's shadow_begin, shadow_fit, char_lag and shadow_frame_end.
 *
 * A frame has one batch per run of the game's draws between the scene
 * renderer's. The zone's draws come before any character is known, so the
 * characters' layers are drawn at the frame's end from every batch's
 * characters, and read by the next frame. Each character is then looked up
 * where it stood when they were drawn (shb_lag).
 */
#ifndef GFX_SCENE_SHADOW_H
#define GFX_SCENE_SHADOW_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../gfx.h"
#include "gfx_fx.h"

/* The draws' shadow uniforms: SH in gfx_scene_hlsl.h, SH in SHADOW_MSL. */
struct shu {
	float m[GFX_SHADOW_CASCADES][16];
	/* reach from the camera, texel, depth range (world units), valid */
	float cas[GFX_SHADOW_CASCADES][4];
	/* the characters in the map (x0, y0, x1, y1), with a margin */
	float cbox[GFX_SHADOW_CASCADES][4];
	float dir[4], cam[4];
	/* cascades, of them the characters', strength, 1 / size */
	float info[4];
	/* the characters' layers: 0 the fitted one, then the cascades' */
	float cm[GFX_SHADOW_CASCADES][16];
	/*
	 * World units a texel in the fitted layer (0: none), 1 / its size,
	 * the penumbra's width (1 the sun's), how the lamps fill the shadow.
	 */
	float ctx[4];
	/* soft shadows: the light's tan(angular radius), gathers, compares */
	float pk[4];
	float sdir[4]; /* toward the light the maps are drawn from */
	float sdirc[GFX_SHADOW_CASCADES][4]; /* each cascade's own */
};

/* The characters' layers drawn at a frame's end, read by the next frame. */
struct sh_lag {
	uint64_t serial; /* the frame they hold */
	uint32_t n; /* cascade layers */
	float cm[2][16];
	float cbox[2][4]; /* their characters, with a margin */
	/* the fitted layer's matrix, texel (0 none), half size */
	float tm[16], ttx, chs;
	/* where each part was: open addressing, cap a power of two */
	uintptr_t *key;
	float (*at)[3];
	uint32_t cap;
};

struct sh_book {
	uint64_t cframe; /* the frame of the last batch */
	uint32_t cdone; /* the host's characters taken so far this frame */
	float near_lo[2], near_hi[2]; /* near ones, in cascade 0's map */
	float cbox[GFX_SHADOW_CASCADES][4];
	float freach; /* the fitted layer's reach from the camera */
	/* the frame's last batch, for the layers at its end */
	GfxShadowFrame lf;
	GfxCharFrame lc;
	uint32_t lnch;
	uint64_t lserial;
	struct sh_lag lag;
};

/* A character part's world position: its first bone through its WORLD. */
static void shb_char_at(const GfxCharFrame *cf, const GfxCharItem *it,
			float at[3])
{
	const float *r = cf->palette + 16 * (size_t)it->palette + 12;
	const float *W = cf->state[it->state].world;

	for (int a = 0; a < 3; ++a)
		at[a] = r[0] * W[a] + r[1] * W[4 + a] + r[2] * W[8 + a] +
			W[12 + a];
}

static uintptr_t shb_char_key(const GfxCharItem *it)
{
	return (uintptr_t)it->vb ^ (uintptr_t)(it->mirror != 0);
}

static uint32_t shb_hash(uintptr_t k)
{
	return (uint32_t)((k >> 4) * 0x9E3779B97F4A7C15ull >> 32);
}

/*
 * How far a character part moved since last frame's layers were drawn (old
 * position minus new). Its lookups shift back by this, so it is shadowed as
 * it stood then. 0 when it was not there or jumped.
 */
static void shb_lag(const struct sh_book *b, uint64_t serial,
		    const GfxCharFrame *cf, const GfxCharItem *it, float d[4])
{
	const struct sh_lag *g = &b->lag;

	d[0] = d[1] = d[2] = d[3] = 0.0f;
	if (!g->cap || g->serial + 1 != serial)
		return;
	uintptr_t k = shb_char_key(it);
	uint32_t h = shb_hash(k) & (g->cap - 1);

	while (g->key[h] && g->key[h] != k)
		h = (h + 1) & (g->cap - 1);
	if (!g->key[h])
		return;
	float now[3];

	shb_char_at(cf, it, now);
	float dx = g->at[h][0] - now[0], dy = g->at[h][1] - now[1],
	      dz = g->at[h][2] - now[2];

	if (dx * dx + dy * dy + dz * dz < 1.0f) {
		d[0] = dx;
		d[1] = dy;
		d[2] = dz;
	}
}

/*
 * A batch's start. On the frame's first batch, or when the host's list
 * shrank, the boxes and taken characters start over (returns 1: the back end
 * drops its items too). Returns how many cascades take characters in *nch.
 */
static int shb_batch(struct sh_book *b, const GfxShadowFrame *f, uint32_t nc,
		     uint64_t serial, uint32_t *nch)
{
	int restart = b->cframe != serial ||
		      (f->chars && f->chars->nitem < b->cdone);

	*nch = f->chars && f->chars->nitem && f->chars->nbones &&
			       f->c[0].valid ?
		       (f->nchar < nc ? f->nchar : nc) :
		       0;
	if (restart) {
		b->near_lo[0] = b->near_lo[1] = 1e30f;
		b->near_hi[0] = b->near_hi[1] = -1e30f;
		for (int i = 0; i < GFX_SHADOW_CASCADES; ++i) {
			b->cbox[i][0] = b->cbox[i][1] = 1e30f;
			b->cbox[i][2] = b->cbox[i][3] = -1e30f;
		}
		b->cdone = 0;
	}
	b->cframe = serial;
	b->freach = fminf(f->c[0].radius,
			  fmaxf(g_fxs.scene_shadow_fit_reach, 0.0f));
	return restart;
}

/* A taken character's position into the cascades' boxes. */
static void shb_box(struct sh_book *b, const GfxShadowFrame *f, uint32_t nch,
		    const float p[3])
{
	float dx = p[0] - f->cam[0], dy = p[1] - f->cam[1],
	      dz = p[2] - f->cam[2];
	int nearby = dx * dx + dy * dy + dz * dz <= b->freach * b->freach;

	for (uint32_t i = 0; i < nch; ++i) {
		const float *C = f->c[i].lmat;

		for (int a = 0; a < 2; ++a) {
			float q = p[0] * C[a] + p[1] * C[4 + a] +
				  p[2] * C[8 + a] + C[12 + a];

			b->cbox[i][a] = fminf(b->cbox[i][a], q);
			b->cbox[i][2 + a] = fmaxf(b->cbox[i][2 + a], q);
			if (i == 0 && nearby) {
				b->near_lo[a] = fminf(b->near_lo[a], q);
				b->near_hi[a] = fmaxf(b->near_hi[a], q);
			}
		}
	}
}

/* The batch's characters are taken: keep it for the frame's end. */
static void shb_took(struct sh_book *b, const GfxShadowFrame *f, uint32_t nch,
		     uint64_t serial)
{
	b->cdone = f->chars->nitem;
	b->lf = *f;
	b->lc = *f->chars;
	b->lf.chars = &b->lc;
	b->lnch = nch;
	b->lserial = serial;
}

/*
 * The cascades to redraw: redraw_mask when the back end draws several at
 * once (gfx_shadow_multi), else redraw alone.
 */
static uint32_t shb_mask(const GfxShadowFrame *f, uint32_t nc)
{
	uint32_t mask = f->redraw_mask & ((1u << nc) - 1);

	if (!(mask & (mask - 1)))
		mask = f->redraw >= 0 && f->redraw < (int32_t)nc ?
			       1u << f->redraw :
			       0;
	return mask;
}

/* The draws' uniforms from the frame, and last frame's characters' layers. */
static void shb_uniforms(struct shu *u, const struct sh_book *b,
			 const GfxShadowFrame *f, uint32_t nc, uint64_t serial,
			 uint32_t fsize)
{
	memset(u, 0, sizeof(*u));
	for (uint32_t i = 0; i < nc; ++i) {
		memcpy(u->m[i], f->c[i].lmat, 64);
		u->cas[i][0] = f->c[i].radius;
		u->cas[i][1] = f->c[i].texel;
		u->cas[i][2] = f->c[i].depth;
		u->cas[i][3] = f->c[i].valid ? 1.0f : 0.0f;
		memcpy(u->sdirc[i],
		       f->c[i].sdir[3] > 0.0f ? f->c[i].sdir : f->sdir, 16);
	}
	memcpy(u->dir, f->dir, 16);
	memcpy(u->cam, f->cam, 16);
	memcpy(u->sdir, f->sdir, 16);
	if (b->lag.serial && b->lag.serial + 1 == serial) {
		memcpy(u->cm[0], b->lag.tm, 64);
		for (uint32_t i = 0; i < b->lag.n; ++i) {
			memcpy(u->cm[1 + i], b->lag.cm[i], 64);
			memcpy(u->cbox[i], b->lag.cbox[i], 16);
		}
		u->info[1] = (float)b->lag.n;
		u->ctx[0] = b->lag.ttx;
	}
	u->ctx[1] = 1.0f / (float)fsize;
	u->ctx[2] = f->soft > 1.0f ? f->soft : 1.0f;
	u->ctx[3] = fmaxf(g_fxs.shadow_fill, 0.0f);
	int hq = g_fxs.shadow_soft_q >= 1.5f, hard = g_fxs.shadow_soft_q < 0.5f;

	u->pk[0] = hard ? 0.0f : f->soft_tan;
	u->pk[1] = hq ? 4.0f : 2.0f;
	u->pk[2] = hq ? 16.0f : 8.0f;
	u->info[0] = (float)nc;
	u->info[2] = f->strength;
	u->info[3] = 1.0f / (float)f->size;
}

/*
 * The shadow lookup's variant (gfx_metal.m's sh_variant): soft (0 one hard
 * compare, 1 the fixed filter, 2 PCSS) in bits 0-1, the probe in bits 2-3,
 * then the characters' layers and the band. The characters always look up
 * their layers: it is how they shade each other.
 */
enum { SHB_CHARSH = 1 << 4, SHB_BAND = 1 << 5 };

static uint32_t shb_variant(int chars)
{
	uint32_t soft = g_fxs.shadow_soft_q < 0.5f   ? 0 :
			g_fxs.shadow_softness > 0.0f ? 2 :
						       1;
	int probe = (int)(g_fxs.scene_shadow_probe + 0.5f);
	uint32_t sv = g_fxs.scene_shadow_chars > 0.0f ? SHB_CHARSH : 0;

	if (g_fxs.scene_shadow_band > 0.0f)
		sv |= SHB_BAND;
	if (probe == 1 || probe == 2)
		sv |= (uint32_t)probe << 2;
	if (probe >= 3 && probe <= 5) {
		soft = 0;
		if (probe != 4)
			sv &= ~(uint32_t)SHB_CHARSH;
		if (probe != 3)
			sv &= ~(uint32_t)SHB_BAND;
	}
	if (chars)
		sv |= SHB_CHARSH;
	return sv | soft;
}

/*
 * A fitted layer round the near characters (extent lo..hi in cascade 0's
 * map, M). Its square is rounded up to a power of two and kept in *hs until
 * they outgrow it or fit in a third of it. Its center snaps to whole texels,
 * so it holds still while they do. Returns 0 when there are none.
 */
static int shb_fit(const float *M, const float lo[2], const float hi[2],
		   uint32_t fsize, float *hs_kept, float tm[16], float *ttx)
{
	if (!(lo[0] <= hi[0] && lo[1] <= hi[1]))
		return 0;
	float half0 = 1.0f / sqrtf(M[0] * M[0] + M[4] * M[4] + M[8] * M[8]);
	/* 1.5 units of margin (positions are hips and feet), two at least */
	float m = 1.5f / half0, minhs = 2.0f / half0;
	float e = 0.5f * fmaxf(hi[0] - lo[0], hi[1] - lo[1]) + m;
	float hs = *hs_kept > 0.0f ? *hs_kept : 1.0f;

	if (e > hs || e < hs * (1.0f / 3.0f))
		hs = exp2f(ceilf(log2f(fmaxf(e, minhs))));
	hs = hs > 1.0f ? 1.0f : hs < minhs ? minhs : hs;
	*hs_kept = hs;
	float tq = 2.0f * hs / (float)fsize; /* a texel, in cascade 0's map */
	float cx = roundf(0.5f * (lo[0] + hi[0]) / tq) * tq,
	      cy = roundf(0.5f * (lo[1] + hi[1]) / tq) * tq;

	memcpy(tm, M, 64);
	for (int r = 0; r < 4; ++r) {
		tm[4 * r] = M[4 * r] / hs;
		tm[4 * r + 1] = M[4 * r + 1] / hs;
	}
	tm[12] = (M[12] - cx) / hs;
	tm[13] = (M[13] - cy) / hs;
	*ttx = 2.0f * hs * half0 / (float)fsize;
	return 1;
}

/*
 * The frame's end: the layers' matrices, boxes and fitted layer, and room
 * for n parts' positions (shb_put). Returns the cascade layers to draw (0:
 * none this frame) and their reach.
 */
static uint32_t shb_end(struct sh_book *b, uint64_t serial, uint32_t fsize,
			uint32_t n, float reach[2])
{
	if (b->lserial != serial || !b->lnch)
		return 0;
	const GfxShadowFrame *f = &b->lf;
	uint32_t nl = b->lnch < 2 ? b->lnch : 2;
	struct sh_lag *g = &b->lag;

	for (uint32_t i = 0; i < nl; ++i) {
		const float *C = f->c[i].lmat;
		/* two and a half units */
		float mi =
			2.5f * sqrtf(C[0] * C[0] + C[4] * C[4] + C[8] * C[8]);

		memcpy(g->cm[i], C, 64);
		reach[i] = f->c[i].radius;
		g->cbox[i][0] = b->cbox[i][0] - mi;
		g->cbox[i][1] = b->cbox[i][1] - mi;
		g->cbox[i][2] = b->cbox[i][2] + mi;
		g->cbox[i][3] = b->cbox[i][3] + mi;
	}
	g->n = nl;
	g->ttx = 0.0f;
	if (g_fxs.scene_shadow_fit > 0.0f)
		shb_fit(f->c[0].lmat, b->near_lo, b->near_hi, fsize, &g->chs,
			g->tm, &g->ttx);
	uint32_t cap = 64;

	while (cap < 2 * n)
		cap *= 2;
	if (cap > g->cap) {
		free(g->key);
		free(g->at);
		g->key = (uintptr_t *)malloc(cap * sizeof(*g->key));
		g->at = (float (*)[3])malloc(cap * sizeof(*g->at));
		g->cap = g->key && g->at ? cap : 0;
		if (!g->cap)
			return 0;
	}
	memset(g->key, 0, g->cap * sizeof(*g->key));
	g->serial = serial;
	b->lserial = 0;
	return nl;
}

/* Where a part was, for the next frame's lookups (after shb_end). */
static void shb_put(struct sh_book *b, uintptr_t k, const float at[3])
{
	struct sh_lag *g = &b->lag;
	uint32_t h = shb_hash(k) & (g->cap - 1);

	while (g->key[h] && g->key[h] != k)
		h = (h + 1) & (g->cap - 1);
	g->key[h] = k;
	memcpy(g->at[h], at, 12);
}

/*
 * Which of nmat layers a character at p goes into: the cascade it falls in
 * and the next, since cascades blend over their last tenth (reach given). Or
 * the one fitted layer (reach NULL), with those within two units of its
 * square. Returns the count, 0 for none; the first in *base.
 */
static uint32_t shb_layers(const float *p, const float *cam, const float *M0,
			   const float *reach, uint32_t nmat, uint32_t *base)
{
	*base = 0;
	if (!reach) {
		float lim = 1.0f + 2.0f * sqrtf(M0[0] * M0[0] + M0[4] * M0[4] +
						M0[8] * M0[8]);

		if (fabsf(p[0] * M0[0] + p[1] * M0[4] + p[2] * M0[8] + M0[12]) >
			    lim ||
		    fabsf(p[0] * M0[1] + p[1] * M0[5] + p[2] * M0[9] + M0[13]) >
			    lim)
			return 0;
		return 1;
	}
	float dx = p[0] - cam[0], dy = p[1] - cam[1], dz = p[2] - cam[2];
	float d2 = dx * dx + dy * dy + dz * dz;
	float lim = g_fxs.scene_shadow_char_far;
	uint32_t i = 0;

	if (d2 > lim * lim)
		return 0;
	while (i < nmat && d2 > (reach[i] + 3.0f) * (reach[i] + 3.0f))
		++i;
	if (i >= nmat)
		return 0;
	*base = i;
	return i + 1 < nmat ? 2 : 1;
}

#endif
