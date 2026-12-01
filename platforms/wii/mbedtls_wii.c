/*
 * What mbedtls needs from the platform on the Wii: a millisecond clock and
 * an entropy source. The Wii has no random service. The entropy is the time
 * base's low bits across busy waits of uneven length, mixed with the
 * console's ID, the time of day and a seed kept on the card between runs.
 * Each output byte is a hash of all of it. Good enough for a sign-in's
 * session keys, not for long-lived secrets.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "mbedtls/platform.h"
#include "mbedtls/platform_time.h"
#include "psa/crypto.h"

#define SEED_PATH "sd:/apps/xi-on-anything/seed.bin"

mbedtls_ms_time_t mbedtls_ms_time(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (mbedtls_ms_time_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* FNV-1a over 64 bits: only a mixer. The security is in what goes in. */
static uint64_t mix(uint64_t h, const void *p, size_t n)
{
	const unsigned char *b = (const unsigned char *)p;

	for (size_t i = 0; i < n; ++i)
		h = (h ^ b[i]) * 0x100000001B3ull;
	return h;
}

static uint64_t jitter(void)
{
	uint64_t h = 0xCBF29CE484222325ull;

	for (int i = 0; i < 64; ++i) {
		uint64_t t0 = gettime();
		uint32_t spin = 0;
		uint32_t n = 200 + (uint32_t)(t0 & 0xFF);

		for (uint32_t k = 0; k < n; ++k)
			__atomic_store_n(&spin, spin + k, __ATOMIC_RELAXED);
		uint64_t d = gettime() - t0;

		h = mix(h, &d, sizeof(d));
	}
	return h;
}

static uint64_t g_state;
static int g_seeded;

static void seed(void)
{
	uint32_t id = 0;
	time_t now = time(NULL);
	unsigned char saved[32] = { 0 };
	uint64_t j;
	FILE *f;

	ES_GetDeviceID(&id);
	g_state = mix(0xCBF29CE484222325ull, &id, sizeof(id));
	g_state = mix(g_state, &now, sizeof(now));
	f = fopen(SEED_PATH, "rb");
	if (f) {
		if (fread(saved, 1, sizeof(saved), f) != sizeof(saved))
			memset(saved, 0, sizeof(saved));
		fclose(f);
	}
	g_state = mix(g_state, saved, sizeof(saved));
	j = jitter();
	g_state = mix(g_state, &j, sizeof(j));
	for (size_t i = 0; i < sizeof(saved); i += 8) {
		uint64_t v;

		j = jitter();
		v = mix(g_state ^ i, &j, sizeof(j));
		memcpy(saved + i, &v, 8);
	}
	/* The next run starts from what this one gathered. */
	f = fopen(SEED_PATH, "wb");
	if (f) {
		fwrite(saved, 1, sizeof(saved), f);
		fclose(f);
	}
	g_seeded = 1;
}

int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags,
				 size_t *estimate_bits, unsigned char *output,
				 size_t output_size)
{
	(void)flags;
	if (!g_seeded)
		seed();
	for (size_t i = 0; i < output_size; ++i) {
		uint64_t j = jitter();

		g_state = mix(g_state, &j, sizeof(j));
		output[i] = (unsigned char)(g_state >> 56);
	}
	*estimate_bits = 8 * output_size;
	return 0;
}
