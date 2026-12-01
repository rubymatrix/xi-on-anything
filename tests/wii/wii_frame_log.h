/*
 * Frames the host tests read back from the device (wl_d3d8_read_frame),
 * kept for a look and a compare. XI_FRAME_LOG names a file that gets one
 * line a frame, "<tag> <n> <w>x<h> <hash>"; XI_FRAME_DUMP names a folder
 * that gets each frame as a binary PPM, <tag>_<n>.ppm. Neither set: nothing.
 */
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static inline void frame_log(const char *tag, const uint8_t *rgba,
			     unsigned int w, unsigned int h)
{
	static unsigned int n;
	const char *path = getenv("XI_FRAME_LOG");
	const char *dir = getenv("XI_FRAME_DUMP");
	const size_t px = (size_t)w * h;

	++n;
	if (path && *path) {
		uint64_t x = 1469598103934665603ull;
		FILE *f;

		for (size_t i = 0; i < px * 4u; ++i)
			x = (x ^ rgba[i]) * 1099511628211ull;
		f = fopen(path, "a");
		if (f) {
			fprintf(f, "%s %u %ux%u %016llx\n", tag, n, w, h,
				(unsigned long long)x);
			fclose(f);
		}
	}
	if (dir && *dir) {
		char name[512];
		FILE *f;

		snprintf(name, sizeof(name), "%s/%s_%u.ppm", dir, tag, n);
		f = fopen(name, "wb");
		if (!f)
			return;
		fprintf(f, "P6\n%u %u\n255\n", w, h);
		for (size_t i = 0; i < px; ++i)
			fwrite(rgba + 4u * i, 1, 3, f);
		fclose(f);
	}
}
