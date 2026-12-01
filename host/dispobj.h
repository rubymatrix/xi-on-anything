/*
 * dispobj's arithmetic, apart from guest memory (host/dispobj.inc,
 * tests/wii/dispobj_test.c): the object cap, the state of an OnDraw, and
 * the nearest objects by distance.
 */
#ifndef DISPOBJ_H
#define DISPOBJ_H

enum { DOH_S_NONE = 0, DOH_S_HIDDEN, DOH_S_OVER, DOH_S_DRAWN };

/*
 * The cap: FFXI_DISPOBJ_MAX when given, else chars_cap's current value when
 * its hook is on, else the default. Never below 1.
 */
static inline int dispobj_cap_value(int dflt, int max_given, int cap_mode,
				    int cap_cur)
{
	int cap = dflt;

	if (!max_given && cap_mode && cap_cur >= 0)
		cap = cap_cur;
	return cap < 1 ? 1 : cap;
}

/*
 * An OnDraw's state from Config 60's counter before and after it: unchanged
 * is the hidden path, under the cap is drawn, else over the cap.
 */
static inline int dispobj_ondraw_state(unsigned int before, unsigned int after,
				       unsigned int limit)
{
	return after == before ? DOH_S_HIDDEN :
	       after < limit   ? DOH_S_DRAWN :
				 DOH_S_OVER;
}

/*
 * The cap smallest of d2[0..n) into pick, as indexes, nearest first, ties
 * by the lower index. Returns how many.
 */
static inline int dispobj_nearest(const float *d2, int n, int cap, int *pick)
{
	int np = 0;

	for (int i = 0; i < n; ++i) {
		int j = np;

		if (np < cap)
			++np;
		else if (d2[i] >= d2[pick[cap - 1]])
			continue;
		else
			j = cap - 1;
		while (j > 0 && d2[pick[j - 1]] > d2[i]) {
			pick[j] = pick[j - 1];
			--j;
		}
		pick[j] = i;
	}
	return np;
}
#endif
