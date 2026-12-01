/*
 * The post-pass that makes a zone draw's raw GX display list from the FIFO
 * bytes of a draw (third_party/xiwl/wl/platform/gx_raw.c), on synthetic spans
 * in libogc's encodings, and its effect on a register file read by WlGxParser:
 * a list's effects over the registers it keeps equal the span's, and none of
 * the per-draw registers is written by it. tools/build_wii.py gxzone4raw-test
 * [--be]. The console's side (the FIFO read, the call) is the console's to
 * check: FFXI_GX_ZONE4RAW_DRY.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_raw.h"
#include "wl/platform/gx_record.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static int g_checks, g_failed;
#define CHECK(c, ...)                                                 \
	do {                                                          \
		g_checks++;                                           \
		if (!(c)) {                                           \
			g_failed++;                                   \
			printf("FAILED %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                          \
			printf("\n");                                 \
		}                                                     \
	} while (0)

/* a span's emitter in the FIFO's encodings */
struct Span {
	uint8_t b[8192];
	uint32_t n, call_at;
};
static void put32(struct Span *s, uint32_t v)
{
	s->b[s->n++] = (uint8_t)(v >> 24), s->b[s->n++] = (uint8_t)(v >> 16),
	s->b[s->n++] = (uint8_t)(v >> 8), s->b[s->n++] = (uint8_t)v;
}
static void bp(struct Span *s, unsigned int reg, uint32_t v)
{
	s->b[s->n++] = 0x61;
	put32(s, (uint32_t)reg << 24 | (v & 0xFFFFFFu));
}
static void cp(struct Span *s, unsigned int reg, uint32_t v)
{
	s->b[s->n++] = 0x08;
	s->b[s->n++] = (uint8_t)reg;
	put32(s, v);
}
static void xf(struct Span *s, unsigned int addr, unsigned int count,
	       uint32_t seed)
{
	s->b[s->n++] = 0x10;
	put32(s, (uint32_t)(count - 1u) << 16 | addr);
	for (unsigned int i = 0; i < count; i++)
		put32(s, seed + i);
}
static void nop(struct Span *s, unsigned int k)
{
	while (k--)
		s->b[s->n++] = 0;
}
static void call(struct Span *s, uint32_t addr, uint32_t bytes)
{
	s->call_at = s->n;
	s->b[s->n++] = 0x40;
	put32(s, addr);
	put32(s, bytes);
}
/* libogc's GX_SetTevColor: RA, then BG three times */
static void tevcolor(struct Span *s, unsigned int n, uint32_t ra, uint32_t bg)
{
	bp(s, 0xE0 + 2 * n, ra);
	bp(s, 0xE1 + 2 * n, bg), bp(s, 0xE1 + 2 * n, bg),
		bp(s, 0xE1 + 2 * n, bg);
}

/* a draw's span: the state, the per-draw loads, the dirty flush and the call */
static void draw_span(struct Span *s, uint32_t tf, int fog)
{
	memset(s, 0, sizeof(*s));
	nop(s, 8);
	bp(s, 0x00, 0x000400 | 0x01), bp(s, 0x40, 0x17), bp(s, 0x41, 0x3002),
		bp(s, 0x43, 0x000);
	bp(s, 0xF3, 0x1), bp(s, 0x28, 0x3F8), bp(s, 0xC0, 0x08F0),
		bp(s, 0xC1, 0x08F2);
	bp(s, 0x43, 0x001); /* PixModeSync */
	tevcolor(s, 1, 0x112233, 0x445566);
	tevcolor(s, 3, tf, tf);
	bp(s, 0x88, 0x1234);
	bp(s, 0x84, 0x56);
	bp(s, 0x94, 0x7);
	if (fog)
		bp(s, 0xEE, 5), bp(s, 0xEF, 6), bp(s, 0xF0, 7), bp(s, 0xF1, 8),
			bp(s, 0xF2, 0xABCDEF);
	xf(s, 0x0000, 12, 0x3F800000u);
	xf(s, 0x0400, 9, 0x3F000000u);
	xf(s, 0x1020, 7, 0x40000000u);
	xf(s, 0x0600, 16, 0x41000000u);
	xf(s, 0x100E, 2, 0x5);
	xf(s, 0x1008, 1, 0x4F), xf(s, 0x1009, 1, 1), xf(s, 0x103F, 1, 2),
		xf(s, 0x1040, 2, 0x10);
	xf(s, 0x00F0, 12, 0x3F800000u);
	cp(s, 0x50, 0x200), cp(s, 0x60, 0x3), cp(s, 0x77, 0x11),
		cp(s, 0x87, 0x22), cp(s, 0x97, 0x33), cp(s, 0x30, 0);
	nop(s, 3);
	call(s, 0x00123400, 0x120);
	nop(s, 31);
}

static unsigned int filter(const struct Span *s, bool tfp, uint8_t *out,
			   WlGxRawInfo *info)
{
	return wl_gx_raw_filter(s->b, s->n, tfp, out, 8192, info);
}

/*
 * what a command stream does to a register file: the kept classes' values and
 * the per-draw classes' (as written)
 */
struct Fx {
	WlGxRegs regs;
	WlGxParser p;
};
static void fx_feed(struct Fx *f, const uint8_t *b, uint32_t n)
{
	WlGxParseHooks h;

	memset(&h, 0, sizeof(h));
	wl_gx_regs_init(&f->regs);
	wl_gx_parser_init(&f->p, &f->regs, &h);
	CHECK(wl_gx_parser_feed(&f->p, b, n), "parser lost the stream (bad %u)",
	      f->p.bad);
}

static int same_effect(const struct Fx *span, const struct Fx *list, bool tfp,
		       char *why, size_t nwhy)
{
	for (unsigned int r = 0; r < 256; r++) {
		if (!wl_gx_raw_bp_compared(r) ||
		    (tfp && (r == 0xE6 || r == 0xE7)))
			continue;
		if (wl_gx_regs_bp_known(&span->regs, r) !=
			    wl_gx_regs_bp_known(&list->regs, r) ||
		    (wl_gx_regs_bp_known(&span->regs, r) &&
		     span->regs.bp[r] != list->regs.bp[r]))
			return snprintf(why, nwhy,
					"BP %02x: span %06x list %06x", r,
					span->regs.bp[r], list->regs.bp[r]),
			       0;
		if (r >= 0xE0 && r < 0xE8 &&
		    (span->regs.tev_reg[r - 0xE0] !=
			     list->regs.tev_reg[r - 0xE0] ||
		     span->regs.tev_konst[r - 0xE0] !=
			     list->regs.tev_konst[r - 0xE0]))
			return snprintf(why, nwhy, "TEV colour %02x", r), 0;
	}
	for (unsigned int r = 0; r < 256; r++)
		if (wl_gx_regs_cp_known(&span->regs, r) !=
			    wl_gx_regs_cp_known(&list->regs, r) ||
		    span->regs.cp[r] != list->regs.cp[r])
			return snprintf(why, nwhy, "CP %02x", r), 0;
	for (unsigned int a = 0; a < WL_GX_XF_WORDS; a++) {
		if (!wl_gx_raw_xf_compared(a))
			continue;
		if (wl_gx_regs_xf_known(&span->regs, a) !=
			    wl_gx_regs_xf_known(&list->regs, a) ||
		    span->regs.xf[a] != list->regs.xf[a])
			return snprintf(why, nwhy, "XF %04x", a), 0;
	}
	return 1;
}

static uint32_t rnd(uint32_t *s)
{
	*s = *s * 1664525u + 1013904223u;
	return *s >> 8;
}

/*
 * a zone draw's span with `maps` texture maps loaded (each map's mode, LOD,
 * image and address registers, a mask write before one of them), the texture
 * flush before the first load and the sync after the last, the scales of the
 * coordinates that read them, a TLUT pointer for map 1; the rest as draw_span's
 */
static void maps_span(struct Span *s, unsigned int maps, uint32_t salt,
		      int sync_between)
{
	memset(s, 0, sizeof(*s));
	nop(s, 8);
	bp(s, 0x00, 0x000400 | 0x01), bp(s, 0x40, 0x17), bp(s, 0x41, 0x3002),
		bp(s, 0x43, 0x000);
	bp(s, 0xF3, 0x1), bp(s, 0x28, 0x3F8 | 0x48000), bp(s, 0xC0, 0x08F0),
		bp(s, 0xC1, 0x08F2);
	bp(s, 0x43, 0x001);
	tevcolor(s, 1, 0x112233, 0x445566);
	/*
	 * (the indirect mask's write: the texture flush before the
	 * first load)
	 */
	if (maps)
		bp(s, 0x0F, 0x000000);
	for (unsigned int m = 0; m < maps; ++m) {
		const unsigned int r0 = m < 4 ? 0x80 + m : 0xA0 + (m - 4),
				   r1 = r0 + 4, ri0 = r0 + 8, ri3 = r0 + 0x14;
		bp(s, r0, 0x000010 + salt + m);
		bp(s, r1, 0x0000C0 + m);
		bp(s, 0xFE,
		   0x00FFFF); /* (a mask: the next write's low 16 bits) */
		bp(s, ri0, 0x01F0F0 + 16 * m + salt);
		bp(s, ri3, 0x00A000 + m + (salt << 4));
		if (m == 1)
			bp(s, r0 + 0x18, 0x000200);
		/* (a sync between two loads: the split refused) */
		if (sync_between && m == 0 && maps > 1)
			bp(s, 0x63, 0);
	}
	bp(s, 0x30, 0x0000FF + salt), bp(s, 0x31, 0x0000FF),
		bp(s, 0x32, 0x00007F);
	xf(s, 0x0000, 12, 0x3F800000u);
	xf(s, 0x1008, 1, 0x4F), xf(s, 0x1009, 1, 1), xf(s, 0x103F, 1, 2),
		xf(s, 0x1040, 2, 0x10);
	cp(s, 0x50, 0x200), cp(s, 0x60, 0x3), cp(s, 0x77, 0x11),
		cp(s, 0x87, 0x22), cp(s, 0x97, 0x33);
	if (maps)
		bp(s, 0x63, 0); /* (GXTexModeSync before the primitive) */
	nop(s, 3);
	call(s, 0x00123400, 0x120);
	nop(s, 31);
}

/*
 * the split's P and M lists: their routes, their sizes, the proof (WlGxParser
 * over both), the refusals
 */
static void test_split(void)
{
	static uint8_t out[8192], p[8192], mb[8][4096];
	static WlGxRegs ra, rb;
	uint8_t *const m[8] = { mb[0], mb[1], mb[2], mb[3],
				mb[4], mb[5], mb[6], mb[7] };
	const uint8_t *mc[8] = { mb[0], mb[1], mb[2], mb[3],
				 mb[4], mb[5], mb[6], mb[7] };
	struct Span s;
	WlGxRawInfo in;
	WlGxRawSplit sp;

	for (unsigned int maps = 0; maps <= 8; ++maps) {
		maps_span(&s, maps, 0, 0);
		unsigned int r =
			wl_gx_raw_filter(s.b, s.n, true, out, sizeof(out), &in);
		CHECK(r == WL_GX_RAW_OK,
		      "split, %u maps: the filter refused (%s)", maps,
		      wl_gx_raw_why_name(r));
		r = wl_gx_raw_split(out, in.bytes, p, sizeof(p), m, 4096, &sp);
		CHECK(r == WL_GX_RAW_SPLIT_OK, "split, %u maps: refused (%s)",
		      maps, wl_gx_raw_split_why_name(r));
		CHECK(sp.maps == (uint8_t)((1u << maps) - 1u),
		      "split, %u maps: the maps %02x", maps, sp.maps);
		CHECK(sp.p_bytes && !(sp.p_bytes & 31u),
		      "split, %u maps: P's bytes %u", maps, sp.p_bytes);
		int pad_ok = 1;

		for (unsigned int k = 0; k < 8; ++k)
			pad_ok &= (sp.m_bytes[k] & 31u) == 0 &&
				  ((sp.maps >> k & 1u) == (sp.m_bytes[k] != 0));
		CHECK(pad_ok,
		      "split, %u maps: M's bytes padded, one a map loaded",
		      maps);
		CHECK(sp.pe == in.pe,
		      "split, %u maps: P's pipe control %x, the list's %x",
		      maps, sp.pe, in.pe);
		CHECK(wl_gx_raw_split_verify(out, in.bytes, p, sp.p_bytes, mc,
					     sp.m_bytes, &ra, &rb),
		      "split, %u maps: P then each M leave GX's registers as the list does",
		      maps);
		/*
		 * (no map register in P; every map's registers in its own M,
		 * each M led by the flush and ended by the sync)
		 */
		{
			struct Fx fp;

			fx_feed(&fp, p, sp.p_bytes);
			int none = 1;

			for (unsigned int reg = 0x80; reg <= 0xBB; ++reg)
				none &= !wl_gx_regs_bp_known(&fp.regs, reg) ||
					reg == 0x9C || reg == 0x9D ||
					reg == 0x9E || reg == 0x9F;
			CHECK(none, "split, %u maps: a map's register in P",
			      maps);
			CHECK(maps == 0 ? 1 :
					  !wl_gx_regs_bp_known(&fp.regs, 0x0F),
			      "split, %u maps: the texture flush left in P",
			      maps);
			wl_gx_parser_free(&fp.p);
		}
		for (unsigned int k = 0; k < maps; ++k) {
			struct Fx fm;

			fx_feed(&fm, mb[k], sp.m_bytes[k]);
			const unsigned int r0 = k < 4 ? 0x80 + k :
							0xA0 + (k - 4);
			CHECK(mb[k][0] == 0x61 && mb[k][1] == 0x0F,
			      "split, map %u of %u: its list led by the texture flush",
			      k, maps);
			CHECK(wl_gx_regs_bp_known(&fm.regs, r0) &&
				      wl_gx_regs_bp_known(&fm.regs,
							  r0 + 0x14) &&
				      !wl_gx_regs_bp_known(&fm.regs, 0x28) &&
				      !wl_gx_regs_bp_known(&fm.regs, 0x30),
			      "split, map %u of %u: its registers and none of the program's",
			      k, maps);
			/*
			 * (the masked write: 0xFE then the image register,
			 * together)
			 */
			CHECK(fm.regs.bp[r0 + 8] ==
				      ((0x01F0F0u + 16u * k) & 0x00FFFFu),
			      "split, map %u of %u: the masked write as the list's (%06x)",
			      k, maps, fm.regs.bp[r0 + 8]);
			wl_gx_parser_free(&fm.p);
		}
	}
	/*
	 * the same textures' maps under another program: the M lists byte for
	 * byte the same (one list in the store), P another
	 */
	{
		static uint8_t out2[8192], p2[8192], mb2[8][4096];
		uint8_t *const m2[8] = { mb2[0], mb2[1], mb2[2], mb2[3],
					 mb2[4], mb2[5], mb2[6], mb2[7] };
		maps_span(&s, 2, 0, 0);
		wl_gx_raw_filter(s.b, s.n, true, out, sizeof(out), &in);
		wl_gx_raw_split(out, in.bytes, p, sizeof(p), m, 4096, &sp);
		struct Span s2;

		maps_span(&s2, 2, 0, 0);
		/* (another program: a TEV stage's colour combiner) */
		for (uint32_t at = 0; at + 5 <= s2.n; ++at)
			if (s2.b[at] == 0x61 && s2.b[at + 1] == 0xC0) {
				s2.b[at + 4] ^= 0x10;
				break;
			}
		WlGxRawInfo in2;
		WlGxRawSplit sp2;

		wl_gx_raw_filter(s2.b, s2.n, true, out2, sizeof(out2), &in2);
		CHECK(wl_gx_raw_split(out2, in2.bytes, p2, sizeof(p2), m2, 4096,
				      &sp2) == WL_GX_RAW_SPLIT_OK,
		      "split: another program refused");
		CHECK(sp.m_bytes[0] == sp2.m_bytes[0] &&
			      !memcmp(mb[0], mb2[0], sp.m_bytes[0]) &&
			      sp.m_bytes[1] == sp2.m_bytes[1] &&
			      !memcmp(mb[1], mb2[1], sp.m_bytes[1]),
		      "split: the same textures' map lists the same bytes under another program");
		CHECK(sp.p_bytes == sp2.p_bytes &&
			      memcmp(p, p2, sp.p_bytes) != 0,
		      "split: another program's P another");
	}
	/*
	 * refused: a sync between two loads (the list kept whole); a mask write
	 * at the list's end; an output with no room
	 */
	maps_span(&s, 3, 0, 1);
	wl_gx_raw_filter(s.b, s.n, true, out, sizeof(out), &in);
	CHECK(wl_gx_raw_split(out, in.bytes, p, sizeof(p), m, 4096, &sp) ==
		      WL_GX_RAW_SPLIT_ORDER,
	      "split: a sync between two loads not refused");
	{
		uint8_t bad[32] = { 0x61, 0x88, 0, 0,	 1,
				    0x61, 0xFE, 0, 0xFF, 0xFF };
		CHECK(wl_gx_raw_split(bad, 10, p, sizeof(p), m, 4096, &sp) ==
			      WL_GX_RAW_SPLIT_BAD,
		      "split: a mask write at the end not refused");
		uint8_t *const none[8] = { NULL };

		CHECK(wl_gx_raw_split(bad, 5, p, sizeof(p), none, 4096, &sp) ==
			      WL_GX_RAW_SPLIT_ROOM,
		      "split: a map with no room not refused");
	}
	/*
	 * the proof finds a wrong split: a map's register dropped from its M
	 * list
	 */
	maps_span(&s, 2, 5, 0);
	wl_gx_raw_filter(s.b, s.n, true, out, sizeof(out), &in);
	wl_gx_raw_split(out, in.bytes, p, sizeof(p), m, 4096, &sp);
	{
		uint32_t mn[8];

		memcpy(mn, sp.m_bytes, sizeof(mn));
		/* (the second map's list cut to its first 32 bytes) */
		mn[1] = 32;
		CHECK(!wl_gx_raw_split_verify(out, in.bytes, p, sp.p_bytes, mc,
					      mn, &ra, &rb),
		      "split: the proof did not find a map's register lost");
		/* and a register of P changed */
		p[2] ^= 1;
		CHECK(!wl_gx_raw_split_verify(out, in.bytes, p, sp.p_bytes, mc,
					      sp.m_bytes, &ra, &rb),
		      "split: the proof did not find P changed");
	}
	/*
	 * a random fuzz: spans of 0-8 maps, values and the order of the
	 * program's writes varied: every split proven
	 */
	{
		uint32_t seed = 12345, proven = 0, tried = 0;

		for (int k = 0; k < 400; ++k) {
			seed = seed * 1664525u + 1013904223u;
			maps_span(&s, seed % 9u, seed >> 20 & 0xFF, 0);
			if (wl_gx_raw_filter(s.b, s.n, (seed >> 8) & 1u, out,
					     sizeof(out), &in) != WL_GX_RAW_OK)
				continue;
			tried++;
			if (wl_gx_raw_split(out, in.bytes, p, sizeof(p), m,
					    4096, &sp) == WL_GX_RAW_SPLIT_OK &&
			    wl_gx_raw_split_verify(out, in.bytes, p, sp.p_bytes,
						   mc, sp.m_bytes, &ra, &rb))
				proven++;
		}
		printf("split: %u of %u random spans split and proven\n",
		       proven, tried);
		CHECK(tried > 300 && proven == tried,
		      "split: the fuzz's spans all split and proven (%u of %u)",
		      proven, tried);
	}
}

int main(void)
{
	static uint8_t out[8192];
	struct Span s;
	WlGxRawInfo in;
	char why[160];

	/* the plain draw */
	draw_span(&s, 0x778899, 1);
	unsigned int r = filter(&s, true, out, &in);

	CHECK(r == WL_GX_RAW_OK, "plain draw refused: %s (missing %x)",
	      wl_gx_raw_why_name(r), in.missing);
	CHECK(in.bytes != 0 && (in.bytes & 31u) == 0,
	      "bytes %u not a multiple of 32", in.bytes);
	CHECK(in.call_address == 0x00123400u && in.call_bytes == 0x120u,
	      "the call %08x %x", in.call_address, in.call_bytes);
	CHECK(in.pe == 0x001u, "the last pipe control %x", in.pe);
	CHECK((in.xf_seen & 7u) == 7u, "per-draw loads seen %x", in.xf_seen);
	/*
	 * five fog registers, REG2's four writes, the matrix, normal matrix,
	 * projection, a light, a channel control
	 */
	CHECK(in.dropped == 5 + 4 + 5 + 0 + 0, "dropped %u", in.dropped);
	{
		struct Fx a, b;

		fx_feed(&a, s.b, s.n);
		fx_feed(&b, out, in.bytes);
		CHECK(same_effect(&a, &b, true, why, sizeof(why)),
		      "effect differs: %s", why);
		/* a per-draw register is not in the list */
		CHECK(!wl_gx_regs_bp_known(&b.regs, 0xEE) &&
			      !wl_gx_regs_bp_known(&b.regs, 0xF2),
		      "fog written by the list");
		CHECK(!wl_gx_regs_xf_known(&b.regs, 0x0000) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x0400) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x1020) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x0600) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x100E),
		      "a per-draw XF register written by the list");
		CHECK(wl_gx_regs_xf_known(&b.regs, 0x00F0) &&
			      wl_gx_regs_xf_known(&b.regs, 0x1008) &&
			      wl_gx_regs_xf_known(&b.regs, 0x1040),
		      "a kept XF register missing");
		CHECK(b.regs.tev_reg[6] == 0 && b.regs.tev_reg[7] == 0,
		      "REG2 written with tfp");
		CHECK(b.regs.tev_reg[2] != 0, "REG0 not written");
		/* order kept: the first byte after the NOPs is genMode */
		CHECK(out[0] == 0x61 && out[1] == 0x00,
		      "genMode first, got %02x %02x", out[0], out[1]);
	}
	/* without tfp REG2 stays */
	r = filter(&s, false, out, &in);
	CHECK(r == WL_GX_RAW_OK && in.dropped == 5 + 5,
	      "tfp off: dropped %u (%s)", in.dropped, wl_gx_raw_why_name(r));
	{
		struct Fx a, b;

		fx_feed(&a, s.b, s.n);
		fx_feed(&b, out, in.bytes);
		CHECK(same_effect(&a, &b, false, why, sizeof(why)),
		      "tfp off, effect differs: %s", why);
		CHECK(b.regs.tev_reg[6] == 0x778899u &&
			      b.regs.tev_reg[7] == 0x778899u,
		      "REG2 kept");
	}
	/* a konst pair at 0xE6/0xE7 (bit 23) is kept with tfp */
	{
		struct Span k = s;

		k.n = 0;
		draw_span(&k, 0x778899, 0);
		/*
		 * replace REG2's by a konst write: find the first 0xE6 and set
		 * bit 23
		 */
		for (uint32_t i = 0; i + 5 <= k.n; i++)
			if (k.b[i] == 0x61 &&
			    (k.b[i + 1] == 0xE6 || k.b[i + 1] == 0xE7))
				k.b[i + 2] |= 0x80;
		r = filter(&k, true, out, &in);
		CHECK(r == WL_GX_RAW_OK && in.dropped == 5,
		      "konst pair dropped with tfp (%u)", in.dropped);
	}
	/* the pass state refusals and the actions */
	struct {
		const char *name;
		unsigned int why;
		void (*add)(struct Span *s);
	} bad[] = {
		{ "token", WL_GX_RAW_ACTION, NULL },
	};
	(void)bad;
#define REFUSE(NAME, WHY, STMT)                                               \
	do {                                                                  \
		struct Span q;                                                \
		draw_span(&q, 1, 0);                                          \
		/* the bytes up to the call, the command, the rest */         \
		struct Span x;                                                \
		memset(&x, 0, sizeof(x));                                     \
		uint32_t at = q.call_at;                                      \
		memcpy(x.b, q.b, at);                                         \
		x.n = at;                                                     \
		STMT;                                                         \
		memcpy(x.b + x.n, q.b + at, q.n - at);                        \
		x.n += q.n - at;                                              \
		unsigned int rr = filter(&x, true, out, &in);                 \
		CHECK(rr == (WHY), "%s: refused as %s, wanted %s", NAME,      \
		      wl_gx_raw_why_name(rr), wl_gx_raw_why_name(WHY));       \
		CHECK(in.bytes == 0, "%s: a list's bytes %u after a refusal", \
		      NAME, in.bytes);                                        \
	} while (0)
	REFUSE("token", WL_GX_RAW_ACTION, bp(&x, 0x47, 0x1234));
	REFUSE("draw done", WL_GX_RAW_ACTION, bp(&x, 0x45, 0x02));
	REFUSE("efb copy", WL_GX_RAW_ACTION, bp(&x, 0x52, 0x4000));
	REFUSE("copy address", WL_GX_RAW_ACTION, bp(&x, 0x4B, 0x4000));
	REFUSE("preload", WL_GX_RAW_ACTION, bp(&x, 0x63, 0x1));
	REFUSE("preload address", WL_GX_RAW_ACTION, bp(&x, 0x60, 0x0));
	REFUSE("tex invalidate", WL_GX_RAW_ACTION, bp(&x, 0x66, 0x0));
	REFUSE("tlut load", WL_GX_RAW_TLUT, bp(&x, 0x64, 0x100));
	REFUSE("tlut load 2", WL_GX_RAW_TLUT, bp(&x, 0x65, 0x100));
	REFUSE("scissor box offset", WL_GX_RAW_PASS, bp(&x, 0x59, 0x100));
	REFUSE("metrics select", WL_GX_RAW_PASS, xf(&x, 0x1006, 1, 0x31000));
	REFUSE("xf 0x1007", WL_GX_RAW_PASS, xf(&x, 0x1007, 1, 1));
	REFUSE("xf error", WL_GX_RAW_ACTION, xf(&x, 0x1000, 1, 0x3F));
	REFUSE("xf unused 0x1014", WL_GX_RAW_ACTION, xf(&x, 0x1014, 1, 1));
	REFUSE("a load across the clip mode", WL_GX_RAW_BAD,
	       xf(&x, 0x1004, 2, 1));
	REFUSE("a primitive", WL_GX_RAW_PRIMITIVE,
	       (x.b[x.n++] = 0x98, x.b[x.n++] = 0, x.b[x.n++] = 0));
	REFUSE("unknown command", WL_GX_RAW_BAD, x.b[x.n++] = 0x77);
	REFUSE("a load across classes", WL_GX_RAW_BAD, xf(&x, 0x0408, 3, 1));
	REFUSE("a matrix slot 1", WL_GX_RAW_ACTION, xf(&x, 0x000C, 12, 1));
	REFUSE("a second call", WL_GX_RAW_NOCALL, call(&x, 0x1000, 32));
	REFUSE("vertex cache invalidate", WL_GX_RAW_ACTION, x.b[x.n++] = 0x48);
	/*
	 * GXTexModeSync (BP 0x63 written 0, the direct layer's before the
	 * primitive after a map's load) is kept, in its place: after the loads,
	 * before nothing else of the list's
	 */
	{
		struct Span q, x;

		draw_span(&q, 1, 0);
		memset(&x, 0, sizeof(x));
		memcpy(x.b, q.b, q.call_at);
		x.n = q.call_at;
		bp(&x, 0x0F,
		   0x0F000000u & 0xFFFFFFu); /* the texture flush's imask */
		bp(&x, 0x63, 0x0);
		memcpy(x.b + x.n, q.b + q.call_at, q.n - q.call_at),
			x.n += q.n - q.call_at;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_OK,
		      "tex mode sync refused: %s (refused %x)",
		      wl_gx_raw_why_name(r), in.refused);
		int sync_at = -1, last_map = -1, parsed = 1;

		for (uint32_t i = 0; i < in.bytes && parsed;) {
			switch (out[i]) {
			case 0x00:
				i++;
				break; /* NOP padding */
			case 0x61:
				if (out[i + 1] == 0x63 && out[i + 2] == 0 &&
				    out[i + 3] == 0 && out[i + 4] == 0)
					sync_at = (int)i;
				if (out[i + 1] >= 0x80 && out[i + 1] <= 0xBB)
					last_map = (int)i;
				i += 5;
				break;
			case 0x08:
				i += 6;
				break;
			case 0x10:
				i += 5 + 4 * (((((uint32_t)out[i + 1] << 8) |
						out[i + 2]) &
					       15u) +
					      1u);
				break;
			default:
				parsed = 0;
				break;
			}
		}
		CHECK(parsed, "the list did not parse");
		CHECK(sync_at >= 0, "tex mode sync not in the list");
		CHECK(sync_at > last_map,
		      "tex mode sync before a map's load (%d, %d)", sync_at,
		      last_map);
		struct Fx a2, b2;

		fx_feed(&a2, x.b, x.n);
		fx_feed(&b2, out, in.bytes);
		CHECK(same_effect(&a2, &b2, true, why, sizeof(why)),
		      "tex mode sync: effect differs: %s", why);
	}
	/* what a refusal names */
	{
		struct Span q, x;

		draw_span(&q, 1, 0);
		memset(&x, 0, sizeof(x));
		memcpy(x.b, q.b, q.call_at);
		x.n = q.call_at;
		xf(&x, 0x1006, 1, 5);
		memcpy(x.b + x.n, q.b + q.call_at, q.n - q.call_at),
			x.n += q.n - q.call_at;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_PASS &&
			      in.refused == (WL_GX_RAW_REF_XF | 0x1006u),
		      "refused names %x", in.refused);
		memset(&x, 0, sizeof(x));
		memcpy(x.b, q.b, q.call_at);
		x.n = q.call_at;
		bp(&x, 0x47, 1);
		memcpy(x.b + x.n, q.b + q.call_at, q.n - q.call_at),
			x.n += q.n - q.call_at;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_ACTION &&
			      in.refused == (WL_GX_RAW_REF_BP | 0x47u),
		      "refused names %x", in.refused);
	}
	/*
	 * The console's captures: the capture's begin forgets the shadows, so
	 * the span held the viewport (XF 0x101A, six words) and the scissor (BP
	 * 0x20, 0x21) of d3d8_view_apply, and the clip mode and dual transform
	 * where a layout's state sends them: the list is made, drops the
	 * viewport and scissor, keeps the clip mode and dual transform, and its
	 * effect is the span's over the kept registers
	 */
	{
		struct Span q, x;

		draw_span(&q, 0x778899, 1);
		memset(&x, 0, sizeof(x));
		uint32_t at = q.call_at;

		memcpy(x.b, q.b, at);
		x.n = at;
		xf(&x, 0x101A, 6, 0x43000000u);
		bp(&x, 0x20, 0x156156);
		bp(&x, 0x21, 0x2F6236);
		xf(&x, 0x1005, 1, 0);
		xf(&x, 0x1012, 1, 1);
		memcpy(x.b + x.n, q.b + at, q.n - at);
		x.n += q.n - at;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_OK,
		      "a capture with the viewport and scissor refused: %s (%x)",
		      wl_gx_raw_why_name(r), in.refused);
		struct Fx a, b;

		fx_feed(&a, x.b, x.n);
		fx_feed(&b, out, in.bytes);
		CHECK(same_effect(&a, &b, true, why, sizeof(why)),
		      "viewport capture, effect differs: %s", why);
		CHECK(wl_gx_regs_xf_known(&a.regs, 0x101A) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x101A) &&
			      !wl_gx_regs_xf_known(&b.regs, 0x101F),
		      "the viewport not dropped");
		CHECK(wl_gx_regs_bp_known(&a.regs, 0x20) &&
			      !wl_gx_regs_bp_known(&b.regs, 0x20) &&
			      !wl_gx_regs_bp_known(&b.regs, 0x21),
		      "the scissor not dropped");
		CHECK(wl_gx_regs_xf_known(&b.regs, 0x1005) &&
			      wl_gx_regs_xf_known(&b.regs, 0x1012) &&
			      b.regs.xf[0x1012] == 1,
		      "clip mode or dual transform not kept");
		CHECK(wl_gx_raw_xf_compared(0x1005) &&
			      wl_gx_raw_xf_compared(0x1012) &&
			      !wl_gx_raw_xf_compared(0x101A),
		      "compared classes");
		/*
		 * the plain draw's drops plus the viewport's one load and the
		 * scissor's two writes
		 */
		CHECK(in.dropped == 5 + 4 + 5 + 3, "dropped %u", in.dropped);
	}
	/*
	 * the classes of the registers libogc's GX writes outside the draw's
	 * own (XF map: Dolphin's XFMemory.h)
	 */
	CHECK(wl_gx_raw_xf_class(0x1005, 1) == WL_GX_RAW_KEPT &&
		      wl_gx_raw_xf_class(0x1006, 1) == WL_GX_RAW_PASS_CLASS &&
		      wl_gx_raw_xf_class(0x1007, 1) == WL_GX_RAW_PASS_CLASS &&
		      wl_gx_raw_xf_class(0x1000, 1) == WL_GX_RAW_REFUSED &&
		      wl_gx_raw_xf_class(0x1004, 1) == WL_GX_RAW_REFUSED,
	      "the pipe's misc registers' classes");
	CHECK(wl_gx_raw_xf_class(0x1012, 1) == WL_GX_RAW_KEPT &&
		      wl_gx_raw_xf_class(0x1013, 5) == WL_GX_RAW_REFUSED &&
		      wl_gx_raw_xf_class(0x101A, 6) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_xf_class(0x1018, 3) == -1,
	      "the dual transform, the unused and the viewport");
	CHECK(wl_gx_raw_bp_class(0x20, false, 0) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_bp_class(0x21, false, 0) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_bp_class(0x59, false, 0) ==
			      WL_GX_RAW_PASS_CLASS,
	      "the scissor's classes");
	/* the call's absence, and a command after it */
	{
		struct Span q;

		draw_span(&q, 1, 0);
		uint32_t at = q.call_at;
		struct Span x = q;

		x.n = at;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_NOCALL, "no call: %s",
		      wl_gx_raw_why_name(r));
		x = q;
		x.b[x.n++] = 0x61;
		put32(&x, 0x45000002u & 0xFF000000u);
		x.n--; /* (a cut command: the byte count is short) */
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_NOCALL, "a command after the call: %s",
		      wl_gx_raw_why_name(r));
		x = q;
		x.n -= 31 + 4;
		r = filter(&x, true, out, &in);
		CHECK(r == WL_GX_RAW_BAD, "a call cut short: %s",
		      wl_gx_raw_why_name(r));
	}
	/* incomplete: each needed register left out in turn */
	{
		static const struct {
			uint8_t tag;
			uint8_t reg;
		} need[] = { { 0x61, 0x00 }, { 0x61, 0x40 }, { 0x61, 0x41 },
			     { 0x61, 0xF3 }, { 0x61, 0xC0 }, { 0x61, 0xC1 },
			     { 0x61, 0x28 }, { 0x08, 0x50 }, { 0x08, 0x60 },
			     { 0x08, 0x77 }, { 0x08, 0x87 }, { 0x08, 0x97 } };
		for (unsigned int i = 0; i < ARRAY_SIZE(need); i++) {
			struct Span q;

			draw_span(&q, 1, 0);
			struct Span x;

			memset(&x, 0, sizeof(x));
			uint32_t at = 0;

			while (at < q.n) {
				uint32_t len =
					q.b[at] == 0x61 ?
						5 :
					q.b[at] == 0x08 ?
						6 :
					q.b[at] == 0x10 ?
						5 + 4 * (((q.b[at + 2]) & 15) +
							 1) :
					q.b[at] == 0x40 ? 9 :
							  1;
				if (!(q.b[at] == need[i].tag &&
				      q.b[at + 1] == need[i].reg))
					memcpy(x.b + x.n, q.b + at, len),
						x.n += len;
				at += len;
			}
			r = filter(&x, true, out, &in);
			CHECK(r == WL_GX_RAW_INCOMPLETE,
			      "%02x %02x left out: %s", need[i].tag,
			      need[i].reg, wl_gx_raw_why_name(r));
			CHECK(in.missing == (need[i].tag == 0x08 ?
						     0x10000u | need[i].reg :
						     need[i].reg),
			      "missing %x", in.missing);
		}
		/* XF 0x1008 and 0x103F */
		for (int k = 0; k < 2; k++) {
			struct Span q;

			draw_span(&q, 1, 0);
			struct Span x;

			memset(&x, 0, sizeof(x));
			uint32_t at = 0;

			while (at < q.n) {
				uint32_t len =
					q.b[at] == 0x61 ?
						5 :
					q.b[at] == 0x08 ?
						6 :
					q.b[at] == 0x10 ?
						5 + 4 * (((q.b[at + 2]) & 15) +
							 1) :
					q.b[at] == 0x40 ? 9 :
							  1;
				uint32_t addr = q.b[at] == 0x10 ?
							(uint32_t)q.b[at + 3]
									<< 8 |
								q.b[at + 4] :
							0;
				if (!(q.b[at] == 0x10 &&
				      addr == (k ? 0x103Fu : 0x1008u)))
					memcpy(x.b + x.n, q.b + at, len),
						x.n += len;
				at += len;
			}
			r = filter(&x, true, out, &in);
			CHECK(r == WL_GX_RAW_INCOMPLETE &&
				      in.missing == (0x20000u |
						     (k ? 0x103Fu : 0x1008u)),
			      "XF %d left out: %s %x", k, wl_gx_raw_why_name(r),
			      in.missing);
		}
	}
	/* the room */
	r = wl_gx_raw_filter(s.b, s.n, true, out, 64, &in);
	CHECK(r == WL_GX_RAW_TOOBIG, "a list over its room: %s",
	      wl_gx_raw_why_name(r));
	/* classes */
	CHECK(wl_gx_raw_bp_class(0xE6, true, 0x1) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_bp_class(0xE6, false, 0x1) == WL_GX_RAW_KEPT,
	      "REG2's class by tfp");
	CHECK(wl_gx_raw_bp_class(0xE4, true, 0x1) == WL_GX_RAW_KEPT,
	      "REG1 kept with tfp");
	CHECK(wl_gx_raw_bp_class(0xFE, false, 0) == WL_GX_RAW_KEPT,
	      "the mask register kept with its write");
	CHECK(wl_gx_raw_xf_class(0x0000, 12) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_xf_class(0x0000, 13) == -1,
	      "the matrix slot's bounds");
	CHECK(wl_gx_raw_xf_class(0x0600, 16) == WL_GX_RAW_DRAW &&
		      wl_gx_raw_xf_class(0x0670, 16) == WL_GX_RAW_DRAW,
	      "the lights' bounds");
	CHECK(wl_gx_raw_xf_class(0x0678, 16) == -1,
	      "a light load past the lights");
	/*
	 * random spans of kept commands, the per-draw ones among them: the
	 * list's effect is the span's over the kept classes, whatever the order
	 */
	{
		uint32_t seed = 12345;
		unsigned int good = 0;

		for (int it = 0; it < 400; it++) {
			struct Span q;

			memset(&q, 0, sizeof(q));
			const bool tfp = rnd(&seed) & 1;

			nop(&q, rnd(&seed) & 7);
			/* the needed registers first, then random ones */
			bp(&q, 0x00, rnd(&seed)), bp(&q, 0x40, rnd(&seed)),
				bp(&q, 0x41, rnd(&seed)),
				bp(&q, 0xF3, rnd(&seed));
			bp(&q, 0xC0, rnd(&seed)), bp(&q, 0xC1, rnd(&seed)),
				bp(&q, 0x28, rnd(&seed));
			cp(&q, 0x50, rnd(&seed)), cp(&q, 0x60, rnd(&seed)),
				cp(&q, 0x77, rnd(&seed)),
				cp(&q, 0x87, rnd(&seed)),
				cp(&q, 0x97, rnd(&seed));
			xf(&q, 0x1008, 1, rnd(&seed));
			xf(&q, 0x103F, 1, rnd(&seed));
			for (int k = 0; k < 40; k++) {
				switch (rnd(&seed) % 7) {
				case 6:
					if (rnd(&seed) & 1)
						xf(&q, 0x101A, 6, rnd(&seed));
					else
						bp(&q, 0x20 + (rnd(&seed) & 1),
						   rnd(&seed));
					xf(&q, rnd(&seed) & 1 ? 0x1005 : 0x1012,
					   1, rnd(&seed) & 1);
					break;
				case 0:
					bp(&q, 0x80 + rnd(&seed) % 0x40,
					   rnd(&seed));
					break;
				case 1:
					bp(&q, 0xC0 + rnd(&seed) % 0x20,
					   rnd(&seed));
					break;
				case 2:
					tevcolor(&q, rnd(&seed) % 4,
						 rnd(&seed) & 0x7FFFFF,
						 rnd(&seed) & 0x7FFFFF);
					break;
				case 3:
					cp(&q, 0x50 + rnd(&seed) % 0x40,
					   rnd(&seed));
					break;
				case 4: {
					static const unsigned int a[] = {
						0x0000, 0x0400, 0x1020, 0x0600,
						0x00F0, 0x1040, 0x0500, 0x100E
					};
					static const unsigned int n[] = {
						12, 9, 7, 16, 12, 4, 12, 2
					};
					unsigned int j = rnd(&seed) % 8;

					xf(&q, a[j], n[j], rnd(&seed));
					break;
				}
				default:
					bp(&q, 0xEE + rnd(&seed) % 5,
					   rnd(&seed));
					break;
				}
			}
			call(&q, 0x20000, 64);
			nop(&q, 15);
			unsigned int rr = filter(&q, tfp, out, &in);

			if (rr != WL_GX_RAW_OK) {
				CHECK(0,
				      "random span %d refused: %s (missing %x)",
				      it, wl_gx_raw_why_name(rr), in.missing);
				continue;
			}
			struct Fx a, b;

			fx_feed(&a, q.b, q.n);
			fx_feed(&b, out, in.bytes);
			if (!same_effect(&a, &b, tfp, why, sizeof(why)))
				CHECK(0, "random span %d: effect differs: %s",
				      it, why);
			else
				good++;
			for (unsigned int reg = 0xE8; reg <= 0xF2; reg++)
				if (wl_gx_regs_bp_known(&b.regs, reg)) {
					CHECK(0,
					      "random span %d: fog register %02x written by the list",
					      it, reg);
					break;
				}
		}
		CHECK(good == 400,
		      "random spans whose list had the span's effect: %u of 400",
		      good);
	}
	/*
	 * mutations the checks above must see: a class table that keeps the
	 * fog, or drops a kept register, changes the effect
	 */
	{
		draw_span(&s, 0x123456, 1);
		r = filter(&s, true, out, &in);
		uint32_t b0 = in.bytes;
		/*
		 * the same span with one kept register's value changed gives a
		 * different list
		 */
		struct Span t = s;

		for (uint32_t i = 0; i + 5 <= t.n; i++)
			if (t.b[i] == 0x61 && t.b[i + 1] == 0x41) {
				t.b[i + 4] ^= 0x7;
				break;
			}
		static uint8_t out2[8192];
		WlGxRawInfo in2;

		r = filter(&t, true, out2, &in2);
		CHECK(r == WL_GX_RAW_OK && in2.bytes == b0 &&
			      memcmp(out, out2, b0) != 0,
		      "a changed kept register must change the list");
		/* ... and a changed per-draw value must not */
		t = s;
		for (uint32_t i = 0; i + 5 <= t.n; i++)
			if (t.b[i] == 0x61 && t.b[i + 1] == 0xEE) {
				t.b[i + 4] ^= 0x7;
				break;
			}
		for (uint32_t i = 0; i + 5 <= t.n; i++)
			if (t.b[i] == 0x10 && t.b[i + 3] == 0x00 &&
			    t.b[i + 4] == 0x00) {
				t.b[i + 8] ^= 0x7;
				break;
			}
		r = filter(&t, true, out2, &in2);
		CHECK(r == WL_GX_RAW_OK && in2.bytes == b0 &&
			      memcmp(out, out2, b0) == 0,
		      "a changed per-draw value changes the list");
	}
	test_split();
	printf("gxzone4raw-test: %d checks, %d failed\n", g_checks, g_failed);
	if (g_failed)
		return 1;
	printf("gxzone4raw-test: %d checks passed\n", g_checks);
	return 0;
}
