/*
 * rt_lookup_any's cache of targets with no translation (runtime/runtime.c,
 * rt_lookup_neg).
 *
 * runtime.c itself, over a small table of fake functions in an image and a
 * second module: rt_lookup_any and rt_call_indirect, with the switch off and
 * on, against a model that is the uncached lookup, through random targets (in
 * the image on a function and off one, in the module, outside both), the image
 * and the module placed again between calls (the cache is dropped), the switch
 * toggled between calls. A translated target must run its function, any other
 * the native handler (the model's: outside both images), never both; an
 * address inside an image with no translation is never taken as native, and a
 * setjmp record at one (rt_setjmp_slot) is still found by the longjmp scan
 * with the switch on.
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

enum {
	IMG = 0x10000000u,
	IMG_SIZE = 0x4000u,
	MOD = 0x20000000u,
	MOD_SIZE = 0x2000u
};
static int g_hit_fn, g_hit_native;
static uint32_t g_last_native;
static void fn_1(Guest *g)
{
	(void)g;
	g_hit_fn = 1;
}

static void fn_2(Guest *g)
{
	(void)g;
	g_hit_fn = 2;
}

static void fn_3(Guest *g)
{
	(void)g;
	g_hit_fn = 3;
}

static void fn_4(Guest *g)
{
	(void)g;
	g_hit_fn = 4;
}

static void fn_5(Guest *g)
{
	(void)g;
	g_hit_fn = 5;
}

const RtEntry rt_table[] = { { IMG + 0x100, fn_1 },
			     { IMG + 0x2000, fn_2 },
			     { IMG + 0x3ff0, fn_3 } };
const unsigned int rt_table_count = 3;
static const RtEntry mod_table[] = { { MOD + 0x10, fn_4 },
				     { MOD + 0x1000, fn_5 } };
static uint32_t mod_delta;
static const RtModule g_mod = { "m", mod_table, 2, &mod_delta, MOD, 0, MOD_SIZE,
				0,   0,		0, 0,	       0,   0 };
const unsigned char rt_table_patch[1];
const uint32_t rt_image_base = IMG, rt_image_timestamp = 0,
	       rt_image_size = IMG_SIZE, rt_image_text_rva = 0,
	       rt_image_text_size = 0, rt_image_packed_rva = 0,
	       rt_image_packed_len = 0, rt_image_oep = 0,
	       rt_image_reloc_rva = 0;
int rt_rdata_check(void)
{
	return 1;
} /* (pe.c's, under build.h FFXI_RDATA: no image is mapped here) */
const RtPatch rt_patches[1];
const unsigned int rt_patch_count;
unsigned char *rt_guest_base;
uint64_t rt_monotonic_ns(void)
{
	return 0;
}

static int native(Guest *g, uint32_t t)
{
	(void)g;
	g_hit_native++;
	g_last_native = t;
	/*
	 * thunks: handled (and one image address, below: called without a
	 * setjmp record first); anything else a bug
	 */
	return t >= 0xFFF00000u || t == IMG + 0x1234;
}

static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void)
{
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t)(rs >> 11);
}

static GuestFn model(uint32_t base, uint32_t t)
{
	if (t >= base && t < base + IMG_SIZE)
		for (unsigned int i = 0; i < rt_table_count; ++i)
			if (rt_table[i].addr + (base - IMG) == t)
				return rt_table[i].fn;
	return NULL;
}

/*
 * 1 when rt_call_indirect at resume, an image address with a setjmp record,
 * takes the guest's longjmp back here. Apart from main so that no local of
 * main lives across the setjmp.
 */
static int longjmp_lands(Guest *g, uint32_t resume)
{
	if (setjmp(*rt_setjmp_slot(g, resume)) == 0) {
		rt_call_indirect(g, resume);
		return 0;
	}
	return 1;
}

int main(void)
{
	long checks = 0, fails = 0;
	const uint32_t ibase = IMG;
	uint32_t mbase = MOD;

	rt_set_native_handler(native);
	rt_set_image(ibase);
	rt_add_module(&g_mod, mbase);
	for (long iter = 0; iter < 400000; ++iter) {
		/*
		 * The image placed again, which drops the cache. The Wii's
		 * translation has RD as 0, so the image stays at its base.
		 */
		if (rnd() % 5000 == 0)
			rt_set_image(ibase);
		rt_lookup_neg = rnd() % 700 ? rt_lookup_neg : (int)(rnd() & 1);
		uint32_t t;

		switch (rnd() % 6) {
		case 0:
			t = ibase + (rt_table[rnd() % 3].addr - IMG);
			break; /* a function */
		case 1:
			t = ibase + rnd() % IMG_SIZE;
			break; /* in the image */
		case 2:
			t = mbase + (rnd() & 1 ? 0x10u : 0x1000u);
			break; /* a module function */
		case 3:
			t = mbase + rnd() % MOD_SIZE;
			break; /* in the module */
		case 4:
			t = 0xFFF00000u + (rnd() % 64) * 16u;
			break; /* a thunk */
		default:
			t = rnd();
			break; /* anything */
		}
		GuestFn want = model(ibase, t);

		if (!want && t >= mbase && t < mbase + MOD_SIZE)
			want = t == mbase + 0x10   ? fn_4 :
			       t == mbase + 0x1000 ? fn_5 :
						     NULL;
		const int outside = !(t >= ibase && t < ibase + IMG_SIZE) &&
				    !(t >= mbase && t < mbase + MOD_SIZE);
		checks++;
		if (rt_lookup_any(t) != want) {
			fails++;
			printf("FAIL lookup %08x neg %d\n", t, rt_lookup_neg);
			continue;
		}
		if (!want && !(outside && t >= 0xFFF00000u))
			/*
			 * (no handler for it: rt_call_indirect would be fatal)
			 */
			continue;
		Guest g;

		memset(&g, 0, sizeof(g));
		g_hit_fn = 0;
		g_hit_native = 0;
		rt_call_indirect(&g, t);
		checks++;
		if (want ? (g_hit_native || g_hit_fn == 0) :
			   (g_hit_fn || g_hit_native != 1 ||
			    g_last_native != t)) {
			fails++;
			printf("FAIL call %08x neg %d fn %d native %d\n", t,
			       rt_lookup_neg, g_hit_fn, g_hit_native);
		}
	}
	/*
	 * a setjmp record at an address in the image with no translation: the
	 * longjmp scan finds it, the switch on or off
	 */
	for (int neg = 0; neg < 2; ++neg) {
		rt_lookup_neg = neg;
		rt_set_image(IMG);
		Guest g;

		memset(&g, 0, sizeof(g));
		g.esp = 0x8000;
		const uint32_t resume = IMG + 0x1234;
		/*
		 * no record yet: an image address with no translation goes
		 * native and is not kept as native
		 */
		{
			Guest g0;

			memset(&g0, 0, sizeof(g0));
			g_hit_native = 0;
			rt_call_indirect(&g0, resume);
			rt_call_indirect(&g0, resume);
			checks++;
			if (g_hit_native != 2)
				fails++,
					printf("FAIL image address without a record (neg %d)\n",
					       neg);
		}
		/* a repeated target: a cache would have it by the second */
		for (int round = 0; round < 3; ++round) {
			checks++;
			if (!longjmp_lands(&g, resume)) {
				fails++;
				printf("FAIL the longjmp scan missed %08x (neg %d, round %d)\n",
				       resume, neg, round);
			}
		}
	}
	if (fails) {
		printf("lookup-test: %ld failures in %ld checks\n", fails,
		       checks);
		return 1;
	}
	printf("lookup-test: %ld checks passed\n", checks);
	return 0;
}
