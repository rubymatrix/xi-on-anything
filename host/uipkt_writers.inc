/*
 * host/uipkt.c's writers, included twice: once with d3d8.c's d3d8_ui_* calls
 * (or the dry check's plan), once for the GX interface
 * (runtime/portable/gfx/gx_nui.h, FFXI_GX_NATIVE_UI=1). W_(name) names each
 * instance's function; O_RS .. O_DRAW are its device calls.
 */
/*
 * the white pass (f_10120945 / f_10120bb0 and after the draw): COLOROP
 * SELECTARG1, INVDESTCOLOR x ZERO, no texture, the four colours white for one
 * draw of this+0x50 and put back
 */
static void W_(white)(uint32_t self)
{
	O_TSS(0, 1, 2);
	O_RS(19, 10);
	O_RS(20, 1);
	O_TEX(0, 0);
	uint32_t c[4];
	for (uint32_t k = 0; k < 4; ++k)
		c[k] = rd32(self + 0x60 + 0x1c * k),
		wr32(self + 0x60 + 0x1c * k, 0xffffffffu);
	O_DRAW(self + 0x50);
	for (uint32_t k = 0; k < 4; ++k)
		wr32(self + 0x60 + 0x1c * k, c[k]);
}
static void W_(white_before)(uint32_t self)
{
	W_(white)(self);
	O_TSS(0, 1, 5);
	O_TEX(0, tex_of(rd32(self + 0x4c)));
	O_RS(19, 5);
	O_RS(20, 2);
}

/*
 * f_10120790(verts, enable, a, b, c), thiscall on the sprite (ret 0x14):
 * ALPHABLENDENABLE (and BLENDOP ADD where the wrapper's +0x913 says the device
 * has it), the blend of the tuple (a, b, c), the quad (a white pass first or
 * after for two of them), the blend's end. Its ErrPrintf calls (f_10017d20) are
 * empty in this build.
 */
static void W_(n_sprite)(uint32_t self, uint32_t verts, uint32_t en, uint32_t a,
			 uint32_t b, uint32_t c, uint32_t W, struct Out *o)
{
	const uint32_t f913 = rd8(W + 0x913);
	int bl = 0;
	if (!en) {
		O_RS(27, 0);
		goto draw;
	}
	O_RS(27, 1);
	if (f913)
		O_RS(171, 1);
	if (a == 0) {
		if (b == 1) {
			if (c == 0) {
				if (f913) {
					O_RS(19, 2);
					O_RS(20, 5);
					O_RS(171, 2);
				} else
					O_RS(27, 0);
			} else if (c == 1) {
				O_RS(19, 5);
				O_RS(20, 6);
			}
		} else if (b == 2) {
			if (c == 0)
				O_RS(27, 0);
			else if (c == 1) {
				O_RS(19, 5);
				O_RS(20, 2);
			} else if (c == 2) {
				O_RS(19, 5);
				O_RS(20, 1);
			}
		}
	} else if (a == 1) {
		if (b == 0) {
			if (c == 0) {
				O_RS(19, 6);
				O_RS(20, 5);
			} else if (c == 1) {
				if (f913) {
					O_RS(19, 5);
					O_RS(20, 2);
					O_RS(171, 3);
				} else {
					W_(white_before)(self);
					bl = 1;
				}
			}
		} else if (b == 1) {
			if (c == 0)
				O_RS(27, 0);
		} else if (b == 2) {
			if (c == 0) {
				O_RS(19, 2);
				O_RS(20, 5);
			} else if (c == 1) {
				O_RS(19, MUT(1) ? 2 : 9);
				O_RS(20, 5);
			} else if (c == 2) {
				O_RS(19, 1);
				O_RS(20, 5);
			}
		}
	} else if (a == 2) {
		if (b == 0) {
			if (c == 1) {
				if (f913) {
					O_RS(19, 5);
					O_RS(20, 2);
					O_RS(171, 3);
				} else {
					W_(white_before)(self);
					bl = 1;
				}
			}
		} else if (b == 1) {
			if (c == 0) {
				if (f913) {
					O_RS(19, 2);
					O_RS(20, 5);
					O_RS(171, 2);
				} else
					O_RS(27, 0);
			} else if (c == 1) {
				if (f913) {
					O_RS(19, 1);
					O_RS(20, 6);
				} else
					O_RS(27, 0);
			}
		}
	}
draw:
	O_VS(0x144);
	O_DRAW(verts);
	if (bl) {
		W_(white)(self);
		O_TSS(0, 1, 5);
	}
	if (!MUT(2))
		O_RS(27, 0);
	if (f913)
		O_RS(171, 1);
	const uint32_t vt = rd32(rd32(W + 0xc));
	o->eax = f913 ? 0 : W;
	o->ecx = (vt & 0xffffff00u) | f913;
	o->edx = f913 ? vt : W;
}

/*
 * the draw f_1011fe10 and f_101203f0 end with: the blend from `blend` (its bits
 * 0-1, 2-3, 6-7), or the sprite's own (+0x2e..+0x30, with +0x2d the enable:
 * f_10120760 when it is 0)
 */
static void W_(build_draw)(uint32_t self, uint32_t blend, uint32_t W)
{
	struct Out o;
	if (blend)
		W_(n_sprite)(self, self + 0x50, 1, blend & 3u,
			     (blend >> 2) & 3u, (blend >> 6) & 3u, W, &o);
	else
		W_(n_sprite)(self, self + 0x50, rd8(self + 0x2d) ? 1u : 0u,
			     rd8(self + 0x2e), rd8(self + 0x2f),
			     rd8(self + 0x30), W, &o);
}

/*
 * f_1011fe10(x, y, sx, sy, colour, blend), thiscall on the sprite (ret 0x18),
 * with its texture found (+0x4c): the texture, ADDRESSU/V WRAP, the four
 * vertices placed at (x, y) + offset * scale - 0.5 and their colours modulated,
 * the quad clipped to the window's rectangle [0, w - 1] x [0, h - 1] (an edge
 * past it moved onto it and its u or v with it; the sprite not drawn when its
 * width or height there is under 1), the draw, the colours, u and v put back,
 * ADDRESSU/V CLAMP
 */
static void W_(n_build)(uint32_t self, const uint32_t *a, uint32_t W,
			unsigned int fcw, struct Out *o)
{
	O_TEX(0, tex_of(rd32(self + 0x4c)));
	O_TSS(0, 13, 1);
	O_TSS(0, 14, 1);
	const float fx = (float)(double)(int32_t)a[0],
		    fy = (float)(double)(int32_t)a[1];
	uint32_t sc[4], su[4], sv[4];
	for (uint32_t k = 0; k < 4; ++k) {
		const uint32_t v = self + 0x50 + 0x1c * k;
		su[k] = rd32(v + 0x14), sc[k] = rd32(v + 0x10),
		sv[k] = rd32(v + 0x18);
		wr32(v + 0x10, modulate(sc[k], a[4]));
		double x = (double)(int16_t)rd16(self + 0xc0 + 2 * k);
		x = fr_cw(fcw, x * (double)u2f(a[2]));
		x = fr_cw(fcw, x + (double)fx);
		x = fr_cw(fcw, x - 0.5);
		st(v, x);
		double y = (double)(int16_t)rd16(self + 0xc8 + 2 * k);
		y = fr_cw(fcw, y * (double)u2f(a[3]));
		y = fr_cw(fcw, y + (double)fy);
		y = fr_cw(fcw, y - 0.5);
		st(v + 4, y);
	}
	const int16_t cw = (int16_t)(uint16_t)(rd16(A_(FFXI_UIPKT_CLIP) + 4) -
					       rd16(A_(FFXI_UIPKT_CLIP)));
	const int16_t ch = (int16_t)(uint16_t)(rd16(A_(FFXI_UIPKT_CLIP) + 6) -
					       rd16(A_(FFXI_UIPKT_CLIP) + 2));
	const float maxx = (float)fr_cw(fcw, (double)cw - 1.0),
		    maxy = (float)fr_cw(fcw, (double)ch - 1.0);
	const uint32_t S = self;
	double d, t, m;
	/* the left edge: v0, v2 */
	if (ld(S + 0x50) < 0.0) {
		d = fr_cw(fcw, ld(S + 0x6c) - ld(S + 0x50));
		if ((d < 0.0 ? -d : d) < 1.0)
			goto skip;
		t = fr_cw(fcw, ld(S + 0x6c) - (double)-0.5f);
		wr32(S + 0x50, 0xbf000000u);
		wr32(S + 0x88, 0xbf000000u);
		t = fr_cw(fcw, t / d);
		m = fr_cw(fcw, ld(S + 0x80) - ld(S + 0x64));
		m = fr_cw(fcw, t * m);
		st(S + 0x64, fr_cw(fcw, ld(S + 0x80) - m));
		st(S + 0x9c, fr_cw(fcw, ld(S + 0xb8) - m));
	}
	/* the right edge: v1, v3 */
	if (MUT(3) ? ld(S + 0x6c) >= (double)maxx :
		     ld(S + 0x6c) > (double)maxx) {
		d = fr_cw(fcw, ld(S + 0x6c) - ld(S + 0x50));
		if ((d < 0.0 ? -d : d) < 1.0)
			goto skip;
		const double n = fr_cw(fcw, (double)maxx - 0.5);
		st(S + 0x6c, n);
		st(S + 0xa4, n);
		t = fr_cw(fcw, n - ld(S + 0x50));
		t = fr_cw(fcw, t / d);
		m = fr_cw(fcw, ld(S + 0x80) - ld(S + 0x64));
		m = fr_cw(fcw, t * m);
		m = fr_cw(fcw, m + ld(S + 0x64));
		st(S + 0x80, m);
		st(S + 0xb8, m);
	}
	/* the top: v0, v1 */
	if (ld(S + 0x54) < 0.0) {
		d = fr_cw(fcw, ld(S + 0x8c) - ld(S + 0x54));
		if ((d < 0.0 ? -d : d) < 1.0)
			goto skip;
		t = fr_cw(fcw, ld(S + 0x8c) - (double)-0.5f);
		wr32(S + 0x54, 0xbf000000u);
		wr32(S + 0x70, 0xbf000000u);
		t = fr_cw(fcw, t / d);
		m = fr_cw(fcw, ld(S + 0xa0) - ld(S + 0x68));
		m = fr_cw(fcw, t * m);
		st(S + 0x68, fr_cw(fcw, ld(S + 0xa0) - m));
		st(S + 0x84, fr_cw(fcw, ld(S + 0xbc) - m));
	}
	/* the bottom: v2, v3 */
	if (ld(S + 0x8c) > (double)maxy) {
		d = fr_cw(fcw, ld(S + 0x8c) - ld(S + 0x54));
		if ((d < 0.0 ? -d : d) < 1.0)
			goto skip;
		const double n = fr_cw(fcw, (double)maxy - 0.5);
		st(S + 0x8c, n);
		st(S + 0xa8, n);
		t = fr_cw(fcw, n - ld(S + 0x54));
		t = fr_cw(fcw, t / d);
		m = fr_cw(fcw, ld(S + 0xa0) - ld(S + 0x68));
		m = fr_cw(fcw, t * m);
		m = fr_cw(fcw, m + ld(S + 0x68));
		st(S + 0xa0, m);
		st(S + 0xbc, m);
	}
	W_(build_draw)(self, a[5], W);
skip:
	for (uint32_t k = 0; k < 4; ++k) {
		const uint32_t v = self + 0x50 + 0x1c * k;
		wr32(v + 0x10, sc[k]), wr32(v + 0x14, su[k]),
			wr32(v + 0x18, sv[k]);
	}
	O_TSS(0, 13, 3);
	O_TSS(0, 14, 3);
	o->eax = 0;
	o->ecx = rd32(rd32(W + 0xc));
	o->edx = W;
}

/*
 * f_101203f0(x, y, sx, sy, u, v, kx, ky, colour, blend, own_uv), thiscall on
 * the sprite (ret 0x2c), with its texture found: ADDRESSU/V WRAP, the texture,
 * the quad at (x, y) + (sx | sx + u, sy | sy + v) * (kx, ky) - 0.5, its colours
 * modulated, its far u and v (u / width + u0 and v / height + v0; or +8 / width
 * and +0xa / height with own_uv) on the sides +0x1c's bits 0 and 1 say, the
 * draw, the colours, u and v put back, ADDRESSU/V CLAMP
 */
static void W_(n_build2)(uint32_t self, const uint32_t *a, uint32_t W,
			 unsigned int fcw, struct Out *o)
{
	const uint32_t S = self;
	O_TSS(0, 13, 1);
	O_TSS(0, 14, 1);
	O_TEX(0, tex_of(rd32(S + 0x4c)));
	const float fa2 = (float)(double)(int32_t)a[2];
	const double A4 = (double)(int64_t)(uint64_t)a[4];
	const float A4f = (float)A4, X1 = (float)fr_cw(fcw, A4 + (double)fa2);
	const float fa3 = (float)(double)(int32_t)a[3];
	const double A5 = (double)(int64_t)(uint64_t)a[5];
	const float A5f = (float)A5, Y1 = (float)fr_cw(fcw, A5 + (double)fa3);
	uint32_t sc[4], su[4], sv[4];
	for (uint32_t k = 0; k < 4; ++k) {
		const uint32_t v = S + 0x60 + 0x1c * k;
		sc[k] = rd32(v);
		wr32(v, modulate(sc[k], a[8]));
		su[k] = rd32(v + 4);
		sv[k] = rd32(v + 8);
	}
	const uint32_t rec = rd32(S + 0x4c), u0 = rd32(S + 0x64);
	const double v0v = ld(S + 0x68);
	const double w = (double)(int32_t)(uint32_t)rd16(rec + 0x24);
	const float hf = (float)(double)(int32_t)(uint32_t)rd16(rec + 0x26);
	const uint8_t own = (uint8_t)a[10];
	double U1, Vn;
	if (!own)
		U1 = fr_cw(fcw, (double)A4f / w),
		U1 = fr_cw(fcw, U1 + (double)u2f(u0)), Vn = (double)A5f;
	else
		U1 = fr_cw(fcw, (double)(int32_t)(int16_t)rd16(S + 8) / w),
		U1 = fr_cw(fcw, U1 + (double)u2f(u0)),
		Vn = (double)(int32_t)(int16_t)rd16(S + 0xa);
	double V1 = fr_cw(fcw, Vn / (double)hf);
	V1 = fr_cw(fcw, V1 + v0v);
	const float V1f = (float)V1;
	const uint8_t sides = rd8(S + 0x1c);
	const double a0 = (double)(int32_t)a[0], a1 = (double)(int32_t)a[1];
	const double kx = (double)u2f(a[6]), ky = (double)u2f(a[7]);
	double x = fr_cw(fcw, (double)fa2 * kx);
	x = fr_cw(fcw, x + a0);
	x = fr_cw(fcw, x - 0.5);
	st(S + 0x50, x);
	double x1 = fr_cw(fcw, (double)X1 * kx);
	x1 = fr_cw(fcw, x1 + a0);
	x1 = fr_cw(fcw, x1 - 0.5);
	st(S + 0x6c, x1);
	st(S + 0x88, x);
	x1 = fr_cw(fcw, (double)X1 * kx);
	x1 = fr_cw(fcw, x1 + a0);
	x1 = fr_cw(fcw, x1 - 0.5);
	st(S + 0xa4, x1);
	double y = fr_cw(fcw, (double)fa3 * ky);
	y = fr_cw(fcw, y + a1);
	y = fr_cw(fcw, y - 0.5);
	st(S + 0x54, y);
	st(S + 0x70, y);
	double y1 = fr_cw(fcw, (double)Y1 * ky);
	y1 = fr_cw(fcw, y1 + a1);
	y1 = fr_cw(fcw, y1 - 0.5);
	st(S + 0x8c, y1);
	y1 = fr_cw(fcw, (double)Y1 * ky);
	y1 = fr_cw(fcw, y1 + a1);
	y1 = fr_cw(fcw, y1 - 0.5);
	st(S + 0xa8, y1);
	if (!(sides & 1)) {
		st(S + 0x80, U1);
		st(S + 0xb8, U1);
		wr32(S + 0x9c, u0);
	} else
		st(S + 0x64, U1), st(S + 0x9c, U1), wr32(S + 0x80, u0),
			wr32(S + 0xb8, u0);
	uint32_t vb;
	memcpy(&vb, &V1f, 4);
	if (!(sides & 2)) {
		st(S + 0x84, v0v);
		wr32(S + 0xa0, vb);
		wr32(S + 0xbc, vb);
	} else
		st(S + 0xa0, v0v), st(S + 0xbc, v0v), wr32(S + 0x68, vb),
			wr32(S + 0x84, vb);
	W_(build_draw)(S, a[9], W);
	for (uint32_t k = 0; k < 4; ++k) {
		const uint32_t v = S + 0x60 + 0x1c * k;
		wr32(v, sc[k]);
		wr32(v + 4, su[k]);
		wr32(v + 8, sv[k]);
	}
	O_TSS(0, 13, 3);
	O_TSS(0, 14, 3);
	o->eax = 0;
	o->ecx = rd32(rd32(W + 0xc));
	o->edx = W;
}

/*
 * f_1011d060(code, at, colour, w, h), thiscall on the glyph's four vertices
 * (ret 0x14): placed at the integer point `at` (+ w x 16, h x 16) - 0.5, u and
 * v from the code's column and row in a 64 x 128 sheet, the colours modulated,
 * the draw (FVF 0x144), the colours put back
 */
static void W_(n_glyph)(uint32_t self, const uint32_t *a, unsigned int fcw,
			struct Out *o)
{
	const uint32_t S = self, at = a[1];
	double x = (double)(int32_t)rd32(at);
	x = fr_cw(fcw, x - 0.5);
	st(S + 0x38, x);
	st(S, x);
	x = fr_cw(fcw, (double)u2f(a[3]) * 16.0);
	x = fr_cw(fcw, x + (double)(int32_t)rd32(at));
	x = fr_cw(fcw, x - 0.5);
	st(S + 0x54, x);
	st(S + 0x1c, x);
	double y = (double)(int32_t)rd32(at + 4);
	y = fr_cw(fcw, y - 0.5);
	st(S + 0x20, y);
	st(S + 4, y);
	y = fr_cw(fcw, (double)u2f(a[4]) * 16.0);
	y = fr_cw(fcw, y + (double)(int32_t)rd32(at + 4));
	y = fr_cw(fcw, y - 0.5);
	st(S + 0x58, y);
	st(S + 0x3c, y);
	const int32_t code = (int16_t)(uint16_t)a[0], col = code % 64,
		      row = code / 64;
	const double dc = (double)col;
	double u = fr_cw(fcw, 0.015625 * dc);
	st(S + 0x4c, u);
	st(S + 0x14, u);
	u = fr_cw(fcw, dc + 1.0);
	u = fr_cw(fcw, u * 0.015625);
	st(S + 0x68, u);
	st(S + 0x30, u);
	const float rf = (float)(double)row;
	double v = fr_cw(fcw, (double)rf * 0.0078125);
	st(S + 0x34, v);
	st(S + 0x18, v);
	v = fr_cw(fcw, (double)rf + 1.0);
	v = fr_cw(fcw, v * 0.0078125);
	st(S + 0x6c, v);
	st(S + 0x50, v);
	uint32_t c[4];
	for (uint32_t k = 0; k < 4; ++k)
		c[k] = rd32(S + 0x10 + 0x1c * k),
		wr32(S + 0x10 + 0x1c * k, modulate(c[k], a[2]));
	O_VS(0x144);
	O_DRAW(S);
	if (!MUT(6))
		for (uint32_t k = 0; k < 4; ++k)
			wr32(S + 0x10 + 0x1c * k, c[k]);
	o->eax = 4;
	o->ecx = S + 0x80;
	o->edx = c[3];
}

/*
 * f_10026ad0(x, y, scale, colour, -), thiscall on the scaled sprite (ret 0x14):
 * its texture (+8's), LINEAR filters and ALPHAREF 0x60 when scale is not 1, the
 * quad (x - 0.5, y - 0.5) + the texture's size x scale in one colour, the draw,
 * the filters and ALPHAREF back. No texture: nothing. Returns 1 when done, 0
 * for the game (never)
 */
static void W_(n_scaled)(Guest *g, uint32_t self, const uint32_t *a, uint32_t W,
			 struct Out *o)
{
	const uint32_t S = self;
	uint32_t rec = rd32(S + 8);
	o->c = 0;
	if (!rec) {
		o->eax = 0;
		o->ecx = S;
		o->edx = g->edx;
		return;
	}
	uint32_t t = rd32(rec + 0x40);
	if (!t && !(t = rd32(rec + 0x44))) {
		o->eax = rec;
		o->ecx = 0;
		o->edx = g->edx;
		return;
	}
	O_TEX(0, t);
	const double sc = (double)u2f(a[2]);
	if (!(sc == 1.0)) {
		O_TSS(0, 17, 2);
		O_TSS(0, 16, 2);
		O_RS(24, 0x60);
	}
	rec = rd32(S + 8);
	const unsigned int fcw = g->fcw;
	const double w = (double)(int32_t)(uint32_t)rd16(rec + 0x24),
		     h = (double)(int32_t)(uint32_t)rd16(rec + 0x26);
	const float wf = (float)fr_cw(fcw, w * sc);
	const double hs = fr_cw(fcw, h * sc);
	const double xm = fr_cw(fcw, (double)(int32_t)a[0] - 0.5);
	const float ym = (float)fr_cw(fcw, (double)(int32_t)a[1] - 0.5);
	st(S + 0xc, xm);
	double x1 = fr_cw(fcw, (double)wf + xm);
	wrf32(S + 0x10, ym);
	wrf32(S + 0x2c, ym);
	wr32(S + 0x1c, a[3]);
	wr32(S + 0x38, a[3]);
	st(S + 0x28, x1);
	st(S + 0x44, xm);
	wr32(S + 0x54, a[3]);
	wr32(S + 0x70, a[3]);
	st(S + 0x60, x1);
	const double y1 = fr_cw(fcw, hs + (double)ym);
	st(S + 0x48, y1);
	st(S + 0x64, y1);
	O_VS(0x144);
	O_DRAW(S + 0xc);
	/*
	 *  fcomp 1.0, fnstsw: eax's low word the status word (the top as it
	 *  was), C0-C3 the compare's
	 */
	const int nan = sc != sc;
	o->c = 1, o->c3 = nan || sc == 1.0, o->c2 = (uint8_t)nan,
	o->c0 = nan || sc < 1.0;
	if (!(sc == 1.0)) {
		O_TSS(0, 17, 2);
		O_TSS(0, 16, 1);
		O_RS(24, 0);
		o->eax = 0;
		o->ecx = rd32(rd32(W + 0xc));
		o->edx = W;
		return;
	}
	o->eax = (uint32_t)o->c3 << 14 | (uint32_t)(g->top & 7u) << 11 |
		 (uint32_t)o->c2 << 10 | (uint32_t)o->c0 << 8;
	o->ecx = 2,
	o->edx = 5; /* (f_1000cd00's DrawPrimitiveUP: count and type) */
}
