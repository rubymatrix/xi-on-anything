/*
 * The character groups' state records. Two parts, both on the host:
 *  1. the filter's indexed mode (third_party/xiwl/wl/platform/gx_raw.c's
 *     wl_gx_raw_filter_indexed) on synthetic spans of a
 *     stage B capture: the array bases (CP 0xA0-0xAF), the vertex cache
 *     invalidate and the env stage's texture matrix load are dropped, and
 *     nothing else; the list does not depend on where the arrays were, the
 *     plain filter's refusals stand;
 *  2. the books (runtime/portable/gfx_gx_charslist.h): records found and new,
 *     the variants a segment keeps, evictions, the
 *     light-set table, the window's live records, the flush and a segment's
 *     drop.
 * tools/build_wii.py gxcharslist-test [--be]. What the console reads (the FIFO
 * span, the call) is the console's to check.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_raw.h"
#include "wl/platform/gx_record.h"
#include "gfx_gx_charslist.h"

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

static uint32_t rnd(uint32_t *s)
{
	*s = *s * 1664525u + 1013904223u;
	return *s >> 8;
}

/*
 * a stage B group's capture span: begin's state, the first half's re-point
 * (array bases, strides) and the vertex cache invalidate, the geometry list's
 * call. `base` the arrays' addresses (the ring's: they differ at each frame)
 */
static void group_span(struct Span *s, uint32_t tf, uint32_t base, bool env)
{
	memset(s, 0, sizeof(*s));
	nop(s, 8);
	bp(s, 0x00, 0x000400 | 0x01), bp(s, 0x40, 0x17), bp(s, 0x41, 0x3002),
		bp(s, 0x43, 0x000);
	bp(s, 0xF3, 0x1), bp(s, 0x28, 0x3F8), bp(s, 0xC0, 0x08F0),
		bp(s, 0xC1, 0x08F2);
	bp(s, 0x43, 0x001);
	tevcolor(s, 1, 0x112233, 0x445566);
	tevcolor(s, 3, tf, tf);
	bp(s, 0x88, 0x1234);
	bp(s, 0x84, 0x56);
	bp(s, 0x94, 0x7);
	xf(s, 0x0000, 12, 0x3F800000u);
	xf(s, 0x0400, 9, 0x3F000000u);
	xf(s, 0x1020, 7, 0x40000000u);
	xf(s, 0x0600, 16, 0x41000000u);
	xf(s, 0x100E, 2, 0x5);
	xf(s, 0x1008, 1, 0x4F), xf(s, 0x1009, 1, 1), xf(s, 0x103F, 1, 2),
		xf(s, 0x1040, 2, 0x10);
	/* (the env stage's texture matrix: the group's) */
	if (env)
		xf(s, 0x00F0, 12, 0x3F800000u + base);
	xf(s, 0x0078, 12, 0x3F800000u); /* (another stage's: the record's) */
	cp(s, 0x50, 0x200), cp(s, 0x60, 0x3), cp(s, 0x77, 0x11),
		cp(s, 0x87, 0x22), cp(s, 0x97, 0x33), cp(s, 0x30, 0);
	cp(s, 0xA0, base), cp(s, 0xA1, base + 0x1000),
		cp(s, 0xA4, base + 0x2000);
	cp(s, 0xB0, 12);
	cp(s, 0xB1, 12);
	cp(s, 0xB4, 8);
	s->b[s->n++] = 0x48; /* (GX_InvVtxCache) */
	nop(s, 3);
	call(s, 0x00123400, 0x120);
	nop(s, 31);
}

static void fx_feed(WlGxRegs *regs, WlGxParser *p, const uint8_t *b, uint32_t n)
{
	WlGxParseHooks h;

	memset(&h, 0, sizeof(h));
	wl_gx_regs_init(regs);
	wl_gx_parser_init(p, regs, &h);
	CHECK(wl_gx_parser_feed(p, b, n), "parser lost the stream (bad %u)",
	      p->bad);
}

static const WlGxRawIndexed k_env = { 0x00F0, 0x00FC };
static const WlGxRawIndexed k_noenv = { 0, 0 };

static unsigned int ifilter(const struct Span *s, bool tfp,
			    const WlGxRawIndexed *o, uint8_t *out,
			    WlGxRawInfo *in, WlGxRawIndexedInfo *ix)
{
	static uint8_t tmp[8192];

	return wl_gx_raw_filter_indexed(s->b, s->n, tfp, out, 8192, in, o, tmp,
					ix);
}

static void test_filter(void)
{
	static uint8_t out[8192], out2[8192];
	struct Span a, b;
	WlGxRawInfo in, in2;
	WlGxRawIndexedInfo ix;

	/*
	 * the plain filter refuses a re-pointed span (the invalidate), the
	 * indexed one takes it
	 */
	group_span(&a, 0x778899, 0x10000000, false);
	unsigned int r = wl_gx_raw_filter(a.b, a.n, true, out, 8192, &in);

	CHECK(r == WL_GX_RAW_ACTION, "the plain filter on a re-point: %s",
	      wl_gx_raw_why_name(r));
	r = ifilter(&a, true, &k_noenv, out, &in, &ix);
	CHECK(r == WL_GX_RAW_OK, "indexed: %s (missing %x)",
	      wl_gx_raw_why_name(r), in.missing);
	CHECK(ix.arrays == (1u | 2u | 16u) && ix.bases == 3 &&
		      ix.invalidates == 1 && ix.xf_dropped == 0,
	      "dropped: arrays %x bases %u invalidates %u xf %u", ix.arrays,
	      ix.bases, ix.invalidates, ix.xf_dropped);
	CHECK(in.bytes != 0 && (in.bytes & 31u) == 0 &&
		      in.call_address == 0x00123400u,
	      "bytes %u call %x", in.bytes, in.call_address);

	/*
	 * the list does not depend on where the arrays were: two frames' spans
	 * (other bases, other factor) give one list
	 */
	group_span(&b, 0x778899, 0x20000000, false);
	unsigned int r2 = ifilter(&b, true, &k_noenv, out2, &in2, NULL);

	CHECK(r2 == WL_GX_RAW_OK && in2.bytes == in.bytes &&
		      memcmp(out, out2, in.bytes) == 0,
	      "the list moved with the arrays' bases");
	/*
	 * (the texture factor is a per-draw register under tfp:
	 * dropped)
	 */
	group_span(&b, 0x123456, 0x20000000, false);
	r2 = ifilter(&b, true, &k_noenv, out2, &in2, NULL);
	CHECK(r2 == WL_GX_RAW_OK && in2.bytes == in.bytes &&
		      memcmp(out, out2, in.bytes) == 0,
	      "the list moved with the texture factor");
	r2 = ifilter(&b, false, &k_noenv, out2, &in2, NULL);
	CHECK(r2 == WL_GX_RAW_OK &&
		      memcmp(out, out2,
			     in.bytes < in2.bytes ? in.bytes : in2.bytes) != 0,
	      "the factor must be in the list without tfp");

	/*
	 * no array register and no invalidate in the list; the strides, VCD and
	 * VAT kept
	 */
	{
		WlGxRegs regs;
		WlGxParser p;

		fx_feed(&regs, &p, out, in.bytes);
		for (unsigned int c = 0xA0; c <= 0xAF; c++)
			CHECK(!wl_gx_regs_cp_known(&regs, c),
			      "CP %02x in the list", c);
		CHECK(wl_gx_regs_cp_known(&regs, 0xB0) &&
			      wl_gx_regs_cp_known(&regs, 0xB4) &&
			      regs.cp[0xB4] == 8,
		      "strides lost");
		CHECK(wl_gx_regs_cp_known(&regs, 0x50) &&
			      wl_gx_regs_cp_known(&regs, 0x77),
		      "VCD or VAT lost");
		CHECK(wl_gx_regs_xf_known(&regs, 0x0078),
		      "another stage's texture matrix lost");
		CHECK(wl_gx_regs_xf_known(&regs, 0x00F0) == 0,
		      "no env matrix in the span: none in the list");
	}

	/*
	 * the env stage's matrix: dropped by its slot, kept without the slot, a
	 * load across the slot's edge kept
	 */
	group_span(&a, 0x778899, 0x10000000, true);
	r = ifilter(&a, true, &k_env, out, &in, &ix);
	CHECK(r == WL_GX_RAW_OK && ix.xf_dropped == 1,
	      "env matrix dropped %u (%s)", ix.xf_dropped,
	      wl_gx_raw_why_name(r));
	{
		WlGxRegs regs;
		WlGxParser p;

		fx_feed(&regs, &p, out, in.bytes);
		CHECK(!wl_gx_regs_xf_known(&regs, 0x00F0) &&
			      !wl_gx_regs_xf_known(&regs, 0x00FB),
		      "env matrix in the list");
		CHECK(wl_gx_regs_xf_known(&regs, 0x0078),
		      "the other matrix dropped with it");
	}
	group_span(&b, 0x778899, 0x30000000, true);
	r2 = ifilter(&b, true, &k_env, out2, &in2, NULL);
	CHECK(r2 == WL_GX_RAW_OK && in2.bytes == in.bytes &&
		      memcmp(out, out2, in.bytes) == 0,
	      "the env matrix's value moved the list");
	r = ifilter(&a, true, &k_noenv, out, &in, &ix);
	CHECK(r == WL_GX_RAW_OK && ix.xf_dropped == 0,
	      "no slot named: nothing dropped");
	{
		WlGxRegs regs;
		WlGxParser p;

		fx_feed(&regs, &p, out, in.bytes);
		CHECK(wl_gx_regs_xf_known(&regs, 0x00F0),
		      "env matrix not kept without its slot");
	}
	{
		const WlGxRawIndexed across = {
			0x00F0, 0x00F8
		}; /* (a 12-word load is not wholly in 8 words) */
		r = ifilter(&a, true, &across, out, &in, &ix);
		CHECK(r == WL_GX_RAW_OK && ix.xf_dropped == 0,
		      "a load across the slot's edge dropped (%u)",
		      ix.xf_dropped);
	}

	/*
	 * what else is refused still is: an action, a primitive, a TLUT load, a
	 * second call, a span cut short
	 */
	group_span(&a, 0x778899, 0x10000000, false);
	{
		struct Span t = a;
		/* a token (BP 0x47) before the call */
		memmove(t.b + t.call_at + 5, t.b + t.call_at, t.n - t.call_at);
		t.b[t.call_at] = 0x61, t.b[t.call_at + 1] = 0x47,
		t.b[t.call_at + 2] = t.b[t.call_at + 3] = t.b[t.call_at + 4] =
			0;
		t.n += 5;
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_ACTION, "a token: %s",
		      wl_gx_raw_why_name(r));
	}
	{
		struct Span t = a;

		t.n = t.call_at + 4; /* (cut short inside the call) */
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_BAD || r == WL_GX_RAW_NOCALL,
		      "a cut call: %s", wl_gx_raw_why_name(r));
		t = a;
		t.n = t.call_at; /* (no call) */
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_NOCALL, "no call: %s",
		      wl_gx_raw_why_name(r));
	}
	{
		struct Span t = a;

		t.b[t.n++] = 0x40, t.b[t.n++] = 0, t.b[t.n++] = 0,
		t.b[t.n++] = 0, t.b[t.n++] = 0x40, t.b[t.n++] = 0,
		t.b[t.n++] = 0, t.b[t.n++] = 0, t.b[t.n++] = 0x20;
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_NOCALL, "a second call: %s",
		      wl_gx_raw_why_name(r));
	}
	{
		struct Span t = a;

		memmove(t.b + 8 + 5, t.b + 8, t.n - 8);
		t.b[8] = 0x61, t.b[9] = 0x64,
		t.b[10] = t.b[11] = t.b[12] = 0; /* (TLUT load) */
		t.n += 5;
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_TLUT, "a TLUT load: %s",
		      wl_gx_raw_why_name(r));
	}
	{
		struct Span t = a;

		memmove(t.b + 8 + 1, t.b + 8, t.n - 8);
		t.b[8] = 0x80; /* (a primitive) */
		t.n++;
		r = ifilter(&t, true, &k_noenv, out, &in, NULL);
		CHECK(r == WL_GX_RAW_PRIMITIVE, "a primitive: %s",
		      wl_gx_raw_why_name(r));
	}

	/*
	 * random spans: bases at random places and values, the invalidate where
	 * it falls: always the one list
	 */
	{
		uint32_t seed = 12345;
		unsigned int good = 0;

		group_span(&a, 0x778899, 0x10000000, true);
		r = ifilter(&a, true, &k_env, out, &in, NULL);
		for (int it = 0; it < 300; it++) {
			/*
			 * (a random array base, a random env matrix value, a
			 * random number of array registers re-pointed)
			 */
			group_span(&b, 0x778899, rnd(&seed) << 4, true);
			struct Span t = b;

			r2 = ifilter(&t, true, &k_env, out2, &in2, NULL);
			if (r2 == WL_GX_RAW_OK && in2.bytes == in.bytes &&
			    memcmp(out, out2, in.bytes) == 0)
				good++;
		}
		CHECK(good == 300, "random bases: one list in %u of 300", good);
	}
}

static void test_books(void)
{
	static struct Charslist c;
	int slot_a, slot_b;

	memset(&c, 0, sizeof(c));

	CHECK(cl_note(&c, &slot_a, 0x1111, 0, 1) == 0 && c.w.new_rec == 1 &&
		      c.held == 1,
	      "a first group is new");
	CHECK(cl_note(&c, &slot_a, 0x1111, 0, 2) == 1 && c.w.hits == 1,
	      "the same group again is found");
	CHECK(cl_note(&c, &slot_b, 0x1111, 0, 3) == 0,
	      "the same key under another segment is another record");
	CHECK(cl_note(&c, &slot_a, 0x2222, 0, 3) == 0 && c.held == 3,
	      "another key under the segment is new");
	CHECK(c.w.groups == 4 && c.w.unlit == 4, "groups %llu unlit %llu",
	      (unsigned long long)c.w.groups, (unsigned long long)c.w.unlit);

	/* the variants: a fifth key under one segment is over the limit */
	memset(&c, 0, sizeof(c));
	for (uint64_t k = 1; k <= 6; k++)
		cl_note(&c, &slot_a, k * 0x10001, 0, 1);
	CHECK(c.w.over_variants == 2 && c.held == 6,
	      "over the variants %llu held %u",
	      (unsigned long long)c.w.over_variants, c.held);

	/* the light-set table */
	memset(&c, 0, sizeof(c));
	cl_note(&c, &slot_a, 5, 77, 1);
	cl_note(&c, &slot_a, 5, 77, 2);
	cl_note(&c, &slot_a, 5, 78, 3);
	CHECK(c.w.ls_derived == 2 && c.w.ls_hits == 1,
	      "light sets derived %llu repeated %llu",
	      (unsigned long long)c.w.ls_derived,
	      (unsigned long long)c.w.ls_hits);

	/* the window: live records, and a flush */
	memset(&c, 0, sizeof(c));
	for (uint64_t k = 1; k <= 10; k++)
		cl_note(&c, &slot_a, k * 7919, 0, 1);
	uint32_t live = 0;
	struct ClWindow w = cl_window_take(&c, &live);

	CHECK(live == 10 && w.groups == 10 && w.new_rec == 10,
	      "live %u groups %llu", live, (unsigned long long)w.groups);
	for (uint64_t k = 1; k <= 4; k++)
		CHECK(cl_note(&c, &slot_a, k * 7919, 0, 2) == 1,
		      "record %llu kept across windows", (unsigned long long)k);
	w = cl_window_take(&c, &live);
	CHECK(live == 4 && w.hits == 4 && w.new_rec == 0 && c.live_max == 10,
	      "second window: live %u hits %llu most %u", live,
	      (unsigned long long)w.hits, c.live_max);
	cl_flush(&c);
	CHECK(c.held == 0 && c.flushes == 1 &&
		      cl_note(&c, &slot_a, 7919, 0, 3) == 0,
	      "a flush gives the records up");

	/* a segment's drop ends only its records */
	memset(&c, 0, sizeof(c));
	cl_note(&c, &slot_a, 1, 0, 1), cl_note(&c, &slot_a, 2, 0, 1),
		cl_note(&c, &slot_b, 1, 0, 1);
	cl_drop_slot(&c, &slot_a);
	CHECK(c.held == 1 && cl_note(&c, &slot_b, 1, 0, 2) == 1 &&
		      cl_note(&c, &slot_a, 1, 0, 2) == 0,
	      "drop of a segment");

	/*
	 * eviction: more records than a bucket holds: the oldest goes, a fresh
	 * one is found; the counts stay consistent
	 */
	memset(&c, 0, sizeof(c));
	uint64_t found = 0;

	for (uint32_t i = 0; i < 20000; i++) {
		const uint64_t k =
			(uint64_t)(i % 3000 + 1) * 0x9E3779B97F4A7C15ull;
		found += (uint64_t)cl_note(&c, &slot_a, k, 0, i);
	}
	CHECK(c.held <= CL_RECS && c.w.evicted > 0 && found > 0,
	      "eviction: held %u evicted %llu found %llu", c.held,
	      (unsigned long long)c.w.evicted, (unsigned long long)found);
	{
		uint32_t used = 0;

		for (uint32_t i = 0; i < CL_RECS; i++)
			used += c.rec[i].used;
		CHECK(used == c.held, "the held count %u is the table's %u",
		      c.held, used);
	}
}

int main(void)
{
	test_filter();
	test_books();
	printf("wii_gxcharslist_test: %d checks, %d failed\n", g_checks,
	       g_failed);
	return g_failed ? 1 : 0;
}
