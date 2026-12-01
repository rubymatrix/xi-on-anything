/* host/dispobj.h on the host: the cap, the OnDraw state, the nearest. */
#include <stdio.h>
#include <stdlib.h>
#include "dispobj.h"

static int fails;
#define CHECK(c)                                                       \
	do {                                                           \
		if (!(c))                                              \
			++fails, fprintf(stderr, "FAIL line %d: %s\n", \
					 __LINE__, #c);                \
	} while (0)

int main(void)
{
	/*
	 * the cap: chars_cap's value when its hook is on and no
	 * FFXI_DISPOBJ_MAX; the given max wins; at least 1
	 */
	CHECK(dispobj_cap_value(15, 0, 0, -1) == 15);
	CHECK(dispobj_cap_value(15, 0, 2, 15) == 15);
	CHECK(dispobj_cap_value(15, 0, 2, 22) == 22);
	CHECK(dispobj_cap_value(15, 0, 2, -1) == 15);
	CHECK(dispobj_cap_value(15, 1, 2, 22) == 15);
	CHECK(dispobj_cap_value(9, 1, 0, -1) == 9);
	CHECK(dispobj_cap_value(15, 0, 1, 0) == 1);
	CHECK(dispobj_cap_value(0, 1, 0, -1) == 1);
	/* the OnDraw state */
	CHECK(dispobj_ondraw_state(4, 4, 15) == DOH_S_HIDDEN);
	CHECK(dispobj_ondraw_state(4, 5, 15) == DOH_S_DRAWN);
	CHECK(dispobj_ondraw_state(14, 15, 15) == DOH_S_OVER);
	CHECK(dispobj_ondraw_state(15, 16, 15) == DOH_S_OVER);
	/*
	 * the nearest: fewer than the cap, ties, a list in order and reversed,
	 * a random run against a sort
	 */
	float d[64];
	int pick[15], np;

	for (int i = 0; i < 5; ++i)
		d[i] = (float)(5 - i);
	np = dispobj_nearest(d, 5, 15, pick);
	CHECK(np == 5 && pick[0] == 4 && pick[1] == 3 && pick[4] == 0);
	for (int i = 0; i < 20; ++i)
		d[i] = 7.0f;
	np = dispobj_nearest(d, 20, 15, pick);
	CHECK(np == 15);
	for (int i = 0; i < 15; ++i)
		CHECK(pick[i] == i);
	srand(7);
	for (int run = 0; run < 2000; ++run) {
		int n = 1 + rand() % 60;

		for (int i = 0; i < n; ++i)
			d[i] = (float)(rand() % 40);
		np = dispobj_nearest(d, n, 15, pick);
		CHECK(np == (n < 15 ? n : 15));
		for (int i = 1; i < np; ++i)
			CHECK(d[pick[i - 1]] < d[pick[i]] ||
			      (d[pick[i - 1]] == d[pick[i]] &&
			       pick[i - 1] < pick[i]));
		int worst = np ? pick[np - 1] : -1;

		for (int i = 0; i < n; ++i) {
			int in = 0;

			for (int k = 0; k < np; ++k)
				in += pick[k] == i;
			if (!in && worst >= 0)
				CHECK(d[i] >= d[worst]);
		}
	}
	if (fails)
		return 1;
	printf("dispobj_test: all passed\n");
	return 0;
}
