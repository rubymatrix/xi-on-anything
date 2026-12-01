/*
 * Levers: the Wii's switches by name (host/levers.h has the parsers and the A/B
 * schedule). host64.c includes this after everything it drives.
 *
 * xi_levers_boot runs first in main (on the Wii, main_wii.c calls it once the
 * arguments are in the environment). It builds the registry, sets the boot
 * levers' variables and reads FFXI_LEVERS and FFXI_LEVER_AB. levers_frame runs
 * from the Present hook, on the game's thread: it applies the runtime levers
 * and runs the A/B. FFXI_LEVERS=list logs every lever with what it does and its
 * default.
 *
 * Patterns make levers too: cfg<id> (a Config value, held by the PS2 profile in
 * modern.c), gx.<switch> (a device switch of gfx_gx.c) and env.<NAME> (any
 * variable, set at the start).
 */
#include "levers.h"

#if defined(FFXI_WII)
#include "gx_nui.h"
#include "mmu_wii.h"
/* The device's levers, in runtime/portable/gfx/gfx_gx.c. */
int gfx_gx_lever_step(const char *name, long val);
int gfx_gx_lever_info(const char *name, unsigned int *kind, long *now);
int gfx_gx_zone3_set(int on);
int gfx_gx_zone3_get(void);
void gfx_gx_zone3_window(int end, int n);
int gfx_gx_zone4_set(int on);
int gfx_gx_zone4_get(void);
int gfx_gx_zone4_key_set(int on);
int gfx_gx_zone4_key_get(void);
int gfx_gx_zone4_neg_set(int on);
int gfx_gx_zone4_neg_get(void);
void gfx_gx_zone4_flush(void);
void gfx_gx_zone4_window(int end, int n);
int gfx_gx_zone4raw_set(int v);
int gfx_gx_zone4raw_get(void);
void gfx_gx_zone4raw_window(int end, int n);
int gfx_gx_zpkt_set(int v);
int gfx_gx_zpkt_get(void);
int gfx_gx_zpktx_set(int v);
int gfx_gx_zpktx_get(void);
int gfx_gx_zpktfast_set(int v);
int gfx_gx_zpktfast_get(void);
int gfx_gx_cpkt_set(int v);
int gfx_gx_cpkt_get(void);
int gfx_gx_cpktpal_set(int v);
int gfx_gx_cpktpal_get(void);
int gfx_gx_charslist_set(int on);
int gfx_gx_charslist_get(void);
void gfx_gx_charslist_flush(void);
void gfx_gx_lightcache_set(int on);
#endif

static struct LvReg g_lv;
static double g_lv_val
	[LV_MAX]; /* the value a lever was last set to (levers without a get) */
static uint8_t g_lv_known[LV_MAX];
static double
	/* a value still to set (LV_LATER), tried each frame */
	g_lv_want[LV_MAX];
static uint8_t g_lv_wanted[LV_MAX];
static struct LvAb g_lv_ab;
static int g_lv_ab_on;
static double g_lv_restore
	[LV_ARMS]
	/* each A/B lever's value before the A/B, put back at its end */
	[LV_MEMBERS];
static uint8_t g_lv_restore_known[LV_ARMS][LV_MEMBERS];
static int
	/*
	 * an A/B lever of the state set still to set (LV_LATER), retried each
	 * frame of the settle
	 */
	g_lv_ab_late;

static void lv_setenv(const char *name, const char *val)
{
#if defined(_WIN32)
	_putenv_s(name, val);
#else
	setenv(name, val, 1);
#endif
}

static int lv_idx(const struct Lever *l)
{
	return (int)(l - g_lv.l);
}

static int lv_get(const struct Lever *l, double *v)
{
	if (l->get && l->get(l, v))
		return 1;
	if (g_lv_known[lv_idx(l)])
		return *v = g_lv_val[lv_idx(l)], 1;
	return 0;
}

/*
 * a runtime lever set now if it can be, else on a later frame: LV_OK, LV_LATER
 * or LV_NEVER
 */
static int lv_set_now(struct Lever *l, double v, const char *why_set)
{
	int i = lv_idx(l);
	char why[160] = "";
	if (l->kind != LV_RUNTIME || !l->set) {
		fprintf(stderr, "[lever] %s: %s\n", l->name,
			l->kind == LV_BOOT ? "only at the start (FFXI_LEVERS)" :
					     "not in this build");
		g_lv_wanted[i] = 0;
		return LV_NEVER;
	}
	int r = l->set(l, v, why, sizeof(why));
#if defined(FFXI_WII)
	if (r == LV_OK && lv_flushes_zone4(l->name))
		gfx_gx_zone4_flush();
	if (r == LV_OK && strcmp(l->name, "charslist") != 0)
		gfx_gx_charslist_flush();
#endif
	if (r == LV_LATER) {
		g_lv_want[i] = v, g_lv_wanted[i] = 1;
		return r;
	}
	g_lv_wanted[i] = 0;
	if (r == LV_OK) {
		g_lv_val[i] = v, g_lv_known[i] = 1;
		if (why_set)
			fprintf(stderr, "[lever] %s = %g (%s)\n", l->name, v,
				why_set);
	} else
		fprintf(stderr, "[lever] %s = %g refused%s%s\n", l->name, v,
			why[0] ? ": " : "", why);
	return r;
}

/* ---- the runtime levers ---- */
static int lv_int(double v, int lo, int hi, int *out)
{
	if (!(v >= lo && v <= hi) || v != (double)(int)v)
		return 0;
	return *out = (int)v, 1;
}

#define LV_RANGE(lo, hi)                                                       \
	do {                                                                   \
		if (!lv_int(v, lo, hi, &n))                                    \
			return snprintf(why, nwhy, "a whole number %d-%d", lo, \
					hi),                                   \
			       LV_NEVER;                                       \
	} while (0)

static int lv_divisor_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	int n;
	(void)l;
	LV_RANGE(0, 4); /* (0: uncapped, a desktop's --fps) */
	g_fps_divisor = (uint32_t)
		n; /* (present_hook writes it to the game each frame) */
	return LV_OK;
}
static int lv_divisor_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_fps_divisor, 1;
}

static int lv_lod_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	int n;
	(void)l;
	LV_RANGE(0, 2);
#if defined(FFXI_HOOK_LOD_PICK) && defined(FFXI_HOOK_LOD_PICK2)
	g_lod_near = n; /* (lod_frame reads it each frame) */
	return LV_OK;
#else
	return snprintf(why, nwhy, "no lod_pick hooks in this build"), LV_NEVER;
#endif
}
static int lv_lod_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_lod_near, 1;
}

static int lv_drawk_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	if (!(v >= 0.25 && v <= 20))
		return snprintf(why, nwhy, "a factor 0.25-20"), LV_NEVER;
	*(l->id ? &g_draw_entities : &g_draw_world) = (float)
		v; /* (fix_draw_distance puts it on the game's each frame) */
	return LV_OK;
}
static int lv_drawk_get(const struct Lever *l, double *v)
{
	return *v = l->id ? g_draw_entities : g_draw_world, 1;
}

/*
 * the character cap (HAVE_CHARS_CAP): id 0 charsmax, 1 charsmin, 2 chars (held
 * at n; 0 not held)
 */
#if defined(HAVE_CHARS_CAP)
static int g_lv_cap_max0 = -1, g_lv_cap_min0,
	   g_lv_cap_held; /* the nominal and floor before any lever; chars' n */
static struct {
	int max, min, cap;
	/*
	 * each pair of nominal and floor's cap when last left (chars_cap's
	 * pressure rule goes on from it)
	 */
} g_lv_caps[8];
static int g_lv_ncaps;

/*
 * the cap's nominal and floor now max and min: unchanged, nothing (the cap goes
 * on adapting); else the cap where this pair left it (or, new, from the nominal
 * as at the start: chars_cap), within the new floor
 */
static void lv_cap_to(int max, int min)
{
	if (min > max && max > 0)
		min = max;
	if (max == g_cap_max_env && min == g_cap_min)
		return;
	int i;
	for (i = 0; i < g_lv_ncaps; ++i)
		if (g_lv_caps[i].max == g_cap_max_env &&
		    g_lv_caps[i].min == g_cap_min)
			break;
	if (i == g_lv_ncaps && g_lv_ncaps < 8)
		g_lv_ncaps++;
	if (i < g_lv_ncaps)
		g_lv_caps[i].max = g_cap_max_env, g_lv_caps[i].min = g_cap_min,
		g_lv_caps[i].cap = g_cap;
	g_cap_max_env = max, g_cap_min = min;
	int cap = -1;
	for (i = 0; i < g_lv_ncaps; ++i)
		if (g_lv_caps[i].max == max && g_lv_caps[i].min == min)
			cap = g_lv_caps[i].cap;
	/*
	 * (-1: chars_cap starts it at the nominal; above it, it brings it down)
	 */
	g_cap = cap >= 0 && cap < min ? min : cap;
}
#endif

static int lv_chars_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
#if defined(HAVE_CHARS_CAP)
	int n;
	if (l->id == 0)
		LV_RANGE(0, 254); /* (0: Config 60's) */
	else if (l->id == 1)
		LV_RANGE(1, 254);
	else
		LV_RANGE(0, 254); /* (0: not held) */
	if (!g_cap_mode)
		return snprintf(
			       why, nwhy,
			       "the character cap is off (FFXI_WII_CHARCAP=0, or not the Wii: FFXI_WII_CHARCAP=1)"),
		       LV_NEVER;
	if (g_lv_cap_max0 < 0)
		g_lv_cap_max0 = g_cap_max_env, g_lv_cap_min0 = g_cap_min;
	if (l->id == 0)
		lv_cap_to(n, g_cap_min);
	else if (l->id == 1)
		lv_cap_to(g_cap_max_env, n);
	else {
		if (n)
			lv_cap_to(n, n);
		else if (g_lv_cap_held)
			lv_cap_to(g_lv_cap_max0, g_lv_cap_min0);
		g_lv_cap_held = n;
	}
	return LV_OK;
#else
	(void)l, (void)v;
	return snprintf(why, nwhy, "no chars_cap hook in this build"), LV_NEVER;
#endif
}
static int lv_chars_get(const struct Lever *l, double *v)
{
#if defined(HAVE_CHARS_CAP)
	return *v = l->id == 2 ? g_lv_cap_held :
		    l->id == 1 ? g_cap_min :
				 g_cap_max_env,
	       1;
#else
	return (void)l, (void)v, 0;
#endif
}

/*
 * nearest first. The hook at 0x10082d92 (chars_cap's) runs after SysDraw loaded
 * the list's head into esi (0x10082d82) and before its pass: the list (head
 * FFXI_ACTOR_LIST 0x1047e728, next +0x54, prev +0x58: XiActor::Link f_10081ae0,
 * Unlink f_10081b60) relinked in order of +0x8c (lv_nearest_order), the head
 * written back and given to the pass in esi. The pass then swaps nothing; what
 * it draws and the cap's count are the game's.
 */
#if defined(FFXI_HOOK_CHARS_CAP) && defined(FFXI_ACTOR_LIST)
#define HAVE_LV_NEAR 1
static int g_lv_near;
static uint32_t g_lv_near_sorts, g_lv_near_frames, g_lv_near_most;

static void lv_near_sort(Guest *g)
{
	enum { MAXN = 1024 };
	static uint32_t node[MAXN];
	static float key[MAXN];
	static int order[MAXN];
	int n = 0;
	for (uint32_t a = rd32(FFXI_ACTOR_LIST + RD); a && n < MAXN;
	     a = rd32(a + 0x54u))
		node[n] = a, key[n] = rdf32(a + 0x8cu), ++n;
	g_lv_near_frames++;
	g_lv_near_most = (uint32_t)n > g_lv_near_most ? (uint32_t)n :
							g_lv_near_most;
	/* (MAXN: a list that long, or one that loops, left as it is) */
	if (n < 2 || n >= MAXN)
		return;
	lv_nearest_order(key, n, order);
	int moved = 0;
	for (int i = 0; i < n && !moved; ++i)
		moved = order[i] != i;
	if (!moved)
		return;
	for (int i = 0; i < n; ++i) {
		uint32_t a = node[order[i]];
		wr32(a + 0x58u, i ? node[order[i - 1]] : 0u);
		wr32(a + 0x54u, i + 1 < n ? node[order[i + 1]] : 0u);
	}
	wr32(FFXI_ACTOR_LIST + RD, node[order[0]]);
	g->esi = node[order[0]];
	g_lv_near_sorts++;
}

static void lv_sysdraw(Guest *g)
{
	if (g_lv_near)
		lv_near_sort(g);
#if defined(HAVE_CHARS_CAP)
	if (g_cap_mode)
		chars_cap(g);
#endif
}
#endif

static int lv_near_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
#if defined(HAVE_LV_NEAR)
	(void)why, (void)nwhy;
	g_lv_near = v != 0;
	extern GuestFn rt_hook_chars_cap;
#if defined(HAVE_CHARS_CAP)
	rt_hook_chars_cap = g_lv_near  ? lv_sysdraw :
			    g_cap_mode ? chars_cap :
					 NULL;
#else
	rt_hook_chars_cap = g_lv_near ? lv_sysdraw : NULL;
#endif
	return LV_OK;
#else
	(void)v;
	return snprintf(
		       why, nwhy,
		       "no chars_cap hook or actor_list address in this build"),
	       LV_NEVER;
#endif
}
static int lv_near_get(const struct Lever *l, double *v)
{
	(void)l;
#if defined(HAVE_LV_NEAR)
	return *v = g_lv_near, 1;
#else
	return (void)v, 0;
#endif
}

/* cfg<id>: modern.c's xi_config_lever */
static int lv_cfg_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	int n;
	LV_RANGE(-1, 0x7fff);
	int r = xi_config_lever(l->id, n);
	if (r == -2)
		snprintf(
			why, nwhy,
			"the game did not take it (out of Config %d's range?), or no Config in this build",
			l->id);
	return r == 0 ? LV_OK : r == -1 ? LV_LATER : LV_NEVER;
}
static int lv_cfg_get(const struct Lever *l, double *v)
{
	int c = xi_config_get(l->id);
	return c >= 0 ? (*v = c, 1) : 0;
}

/* gx.<switch>: gfx_gx.c's FFXI_GX_STEP switches, at the next present */
static int lv_gx_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
#if defined(FFXI_WII)
	int r = gfx_gx_lever_step(l->key, (long)v);
	if (r == -2)
		return snprintf(why, nwhy,
				"no device switch %s (gfx_gx.c GX_SWITCHES)",
				l->key),
		       LV_NEVER;
	if (r < 0)
		return snprintf(why, nwhy, "too many switches at once"),
		       LV_LATER;
	return LV_OK;
#else
	(void)l, (void)v;
	return snprintf(why, nwhy, "the Wii's device switches (gfx_gx.c)"),
	       LV_NEVER;
#endif
}
static int lv_gx_get(const struct Lever *l, double *v)
{
#if defined(FFXI_WII)
	long now;
	if (gfx_gx_lever_info(l->key, NULL, &now) < 0)
		return 0;
	return *v = (double)now, 1;
#else
	return (void)l, (void)v, 0;
#endif
}

/* gxchars: stage A paused (0) or back (1) */
static int lv_gxchars_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (gxchars_pause(v == 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot (FFXI_GX_CHARS=1 arms it; FFXI_LEVERS or FFXI_LEVER_AB naming gxchars "
			       "sets it, on the Wii)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxchars_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxchars_on() && !gxchars_paused(), 1;
}

/* gxzone: stage Z1 paused (0) or back (1) */
static int lv_gxzone_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	(void)l;
	if (gxzone_pause(v == 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot (FFXI_GX_ZONE=1 arms it; FFXI_LEVERS or FFXI_LEVER_AB naming gxzone "
			       "sets it, on the Wii)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxzone_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxzone_on() && !gxzone_paused(), 1;
}

#if defined(FFXI_WII)
/*
 * gxzone3: stage Z3, the zone's run (runtime/portable/gfx/gfx_gx.c,
 * gfx_gx_zone.h; xiwl's wl_d3d8_external_again), paused or back (1); armed at
 * boot by FFXI_GX_ZONE3=1 with Z1 and Z2
 */
static int lv_gxzone3_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (gfx_gx_zone3_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_ZONE3=1 with FFXI_GX_ZONE=1 and FFXI_GX_WORLD=1 arms it; "
			       "FFXI_LEVERS or FFXI_LEVER_AB naming gxzone3 sets FFXI_GX_ZONE3)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxzone3_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zone3_get(), 1;
}

/*
 * gxzone4: stage Z4, the zone draw as a list call
 * (runtime/portable/gfx/gfx_gx.c, gfx_gx_zone4.h; xiwl's wl_d3d8_z4_*), paused
 * (0: every zone draw the old path, the records kept) or back (1, or 2: the
 * same, level 2's display lists of a record not built); armed at boot by
 * FFXI_GX_ZONE4=1 with Z1 and Z2
 */
static int lv_gxzone4_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (gfx_gx_zone4_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_ZONE4=1 with FFXI_GX_ZONE=1 and FFXI_GX_WORLD=1 arms it; "
			       "FFXI_LEVERS or FFXI_LEVER_AB naming gxzone4 sets FFXI_GX_ZONE4)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxzone4_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zone4_get(), 1;
}

/*
 * gxzone4raw: bit 0, a Z4 record's state as a raw GX display list made from the
 * FIFO bytes of its capture draw, called at a hit in place of the record's
 * setters (1), or the setters replayed as before (0: level 1); bit 1 (value 2),
 * the hoist: a zone submesh draw whose record is known is drawn before
 * d3d8_host_draw, replaying level 1 exactly, its record found by the game's own
 * model; armed at boot by FFXI_GX_ZONE4RAW=1 (bit 0: the console's: the host
 * has no FIFO) or 2 (bit 1: the hoist, also on the host). Not a switch of the
 * picture's state (the records of before stay): the flush a lever set makes is
 * not made for it
 */
static int lv_gxzone4raw_set(const struct Lever *l, double v, char *why,
			     size_t nwhy)
{
	(void)l;
	const int r = gfx_gx_zone4raw_set(v != 0 ? (int)v : 0);
	if (r == -1)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_ZONE4RAW=1 on the console, with Z4 on; FFXI_LEVERS or FFXI_LEVER_AB "
			       "naming gxzone4raw sets it)"),
		       LV_NEVER;
	if (r == -2)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 to 3: bit 0 raw lists, bit 1 the hoist)",
			       v),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxzone4raw_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zone4raw_get(), 1;
}

/*
 * zpkt: 2, a zone submesh draw whose way found its record (the hoist under
 * gxzone4raw value 2 or 3) drawn by the packet runtime, in segments: the
 * record's program and map lists called where it is not the record GX holds,
 * the instance's matrices once an instance and z bias class, the light set, the
 * fog and the texture factor where they moved; 1, slice 1's run of the same
 * records (their lists called by the raw run, every load made). Armed at boot
 * by FFXI_GX_ZPKT=2 with the hoist (the records' raw lists split into the two
 * kinds, kept by their bytes); its row the table's last (the design's section
 * 9)
 */
static int lv_zpkt_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (v != 1 && v != 2)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (1 slice 1's run, 2 the runtime)",
			       v),
		       LV_NEVER;
	if (gfx_gx_zpkt_set((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_ZPKT=2 with the hoist: FFXI_GX_ZONE4RAW 2 or 3, Z4 on)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_zpkt_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zpkt_get(), 1;
}

/*
 * zpktx: the misses made hits, a bit each, off by default: 1 the lamps (a
 * point-lit draw's light choice made at the run, as the PS2's
 * DrawBGModelWithPointLight, with brightvtx's half by the vertices), 2 a stage
 * read with none bound kept, 4 the processor-lit draws , 8 the light sets made
 * at the run (the camera turning), 16 the body's setters deferred. Armed with
 * the runtime (FFXI_GX_ZPKT=2, FFXI_GX_ZPKTX its boot value); the records are
 * kept across its A/B: a record of a kind whose bit is off is refused at a run
 */
static int lv_zpktx_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	const int r = v >= 0 && v <= 31 && v == (double)(int)v ?
			      gfx_gx_zpktx_set((int)v) :
			      -2;
	if (r == -1)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (the packet runtime: FFXI_GX_ZPKT=2 with the hoist)"),
		       LV_NEVER;
	if (r == -2)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 to 31: bits 1 lamps, 2 none bound, 4 processor-lit, 8 sets at the run, 16 "
			       "setters deferred)",
			       v),
		       LV_NEVER;
	return LV_OK;
}
static int lv_zpktx_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zpktx_get(), 1;
}

/*
 * zpktfast: the zone's runtime hit with less work above and around it, each
 * item exact, off by default: 1 every item; else a bit each: 2 the lamps (the
 * passes numbered by their content, so that an instance's light set outlives a
 * frame drawn under two passes (any odd value every item, 1 the Wii's default);
 * the instances' sets found by their index, not a scan of every set; a set made
 * in one light step, begin's and d3d8_ff_known's), 4 the lights' copy left in
 * the hoist's packet where it holds it; 8 the records' heads by their number;
 * 16 the draw's values held by their words, the Z1 packet in its own fields; 32
 * the scene's step once a hit, the sun's directions by their words; 64 the
 * front's gates held for the segment. Armed with the runtime (FFXI_GX_ZPKT=2,
 * FFXI_GX_ZPKT_FAST its boot value); nothing is flushed at its switch
 */
static int lv_zpktfast_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	const int r = v >= 0 && v <= 127 && v == (double)(int)v ?
			      gfx_gx_zpktfast_set((int)v) :
			      -2; /* (any odd value every item) */
	if (r == -1)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (the packet runtime: FFXI_GX_ZPKT=2 with the hoist)"),
		       LV_NEVER;
	if (r == -2)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 off, 1 every item; else bits 2 the lamps, 4 the lights' copy, 8 the heads, 16 the "
			       "values, 32 the scene's step, 64 the gates held; any odd value every item)",
			       v),
		       LV_NEVER;
	return LV_OK;
}
static int lv_zpktfast_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zpktfast_get(), 1;
}

/*
 * cpkt: 1, a stage B character group whose way (on the mesh's segment: the
 * group's V, the characters' read set's id, its textures, its light set's half)
 * names its record drawn by the packet runtime in segments of the zone's
 * protocol: the record's lists where GX holds another's, the instance's
 * matrices, the light set, fog and texture factor where they moved, each half's
 * arrays and the segment's list; 0 the whole path (d3d8_native_group) as
 * before. Armed at boot by FFXI_GX_CPKT=1; the records are kept across its A/B
 * (lv_flushes_zone4's exceptions)
 */
static int lv_cpkt_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (v != 0 && v != 1)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 the whole path, 1 the runtime)",
			       v),
		       LV_NEVER;
	if (gfx_gx_cpkt_set((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_CPKT=1, with stage B and Z4)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_cpkt_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_cpkt_get(), 1;
}

/*
 * cpktpal: with cpkt 1, a palette group (the mesh's bind columns, its halves'
 * blocks, the segment's palette list) on the runtime too (1, FFXI_GX_CPKT_PAL
 * unset), or the whole path for it (0: FFXI_GX_CPKT_PAL=0 at boot). The records
 * are kept across its A/B (lv_flushes_zone4's exceptions)
 */
static int lv_cpktpal_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (v != 0 && v != 1)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 the palette groups the whole path's, 1 the runtime's)",
			       v),
		       LV_NEVER;
	if (gfx_gx_cpktpal_set((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_CPKT=1, with stage B and Z4)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_cpktpal_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_cpktpal_get(), 1;
}

/*
 * charslist: the character groups' state records. Built so far: the books (a
 * record per (mesh segment, state key), the variants a segment holds, the light
 * sets that repeat) counted at each stage B group, the groups drawn as before;
 * the raw state lists and their run are not built. Armed at boot by
 * FFXI_GX_CHARSLIST=1
 */
static int lv_charslist_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l;
	if (gfx_gx_charslist_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_CHARSLIST=1 with FFXI_GX_CHARS=2; FFXI_LEVERS or FFXI_LEVER_AB "
			       "naming charslist sets it)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_charslist_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_charslist_get(), 1;
}

/*
 * z4key: Z4's key left without the values the draw's state does not read, and
 * the captures held under a MEM2 floor (runtime/portable/gfx/gfx_gx.c;
 * FFXI_GX_ZONE4_FLOOR_KB, FFXI_GX_ZONE4_CHURN=1 logs which fields move)
 */
static int lv_z4key_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (gfx_gx_zone4_key_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (Z4 is: FFXI_GX_ZONE4 with Z1 and Z2)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_z4key_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zone4_key_get(), 1;
}

/*
 * z4neg: a zone draw whose Z4 capture was not kept for the draw's own state
 * (not armed, a texture, no begin, overflow) is not armed again for 32 frames
 * (runtime/portable/gfx/gfx_gx_zone4.h; FFXI_GX_ZONE4_NEG); 2 also the churn
 * slots (N6-host: a draw outside the zone's body whose captures are never hit,
 * its key new at each miss, not armed for 32 frames)
 */
static int lv_z4neg_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (v != 0 && v != 1 && v != 2)
		return snprintf(
			       why, nwhy,
			       "%g is not a value (0 off, 1 the negative cache, 2 with the churn slots)",
			       v),
		       LV_NEVER;
	if (gfx_gx_zone4_neg_set((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (Z4 is: FFXI_GX_ZONE4 with Z1 and Z2)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_z4neg_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gfx_gx_zone4_neg_get(), 1;
}

/*
 * layout: the DOL's .text in a console profile's order. Build time:
 * build_wii.py host --layout <order> (or XI_WII_LAYOUT) links the same objects
 * with the order and defines xi_wii_layout as the order file's hash; a default
 * link leaves it undefined, so its address is 0. Read only here: its A/B is a
 * pair of DOLs, a boot each
 */
extern const char xi_wii_layout[] __attribute__((weak));
static unsigned int lv_layout_tag(void)
{
	return (unsigned)(uintptr_t)xi_wii_layout;
}
static int lv_layout_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	return (void)l, lv_layout_check(lv_layout_tag(), v, why, nwhy);
}
static int lv_layout_get(const struct Lever *l, double *v)
{
	return (void)l, *v = lv_layout_tag() != 0, 1;
}
#endif

/*
 * lightcache: the lights' camera-space numbers made once for a light's and the
 * VIEW's generation (d3d8.c build_draw, and on the Wii the device's lamps_of);
 * FFXI_LIGHTCACHE_DRY=1 computes both ways and compares
 */
static int lv_lightcache_set(const struct Lever *l, double v, char *why,
			     size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	d3d8_lightcache_set(v != 0);
#if defined(FFXI_WII)
	gfx_gx_lightcache_set(v != 0);
#endif
	return LV_OK;
}
static int lv_lightcache_get(const struct Lever *l, double *v)
{
	return (void)l, *v = d3d8_lightcache_get() != 0, 1;
}

/*
 * skinps: gxc_skin on paired singles with dcbz on its output
 * (host/gxchars_core.c). FFXI_GX_CHARS_SKINPS_DRY=1 (read when the lever is
 * set) computes the scalar skin beside it and counts the differences
 */
static int lv_skinps_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	(void)l;
	const char *d = getenv("FFXI_GX_CHARS_SKINPS_DRY");
	gxc_skinps_dry(v != 0 && d && d[0] == '1');
	return gxc_skinps_set(v != 0, why, (unsigned)nwhy) < 0 ? LV_NEVER :
								 LV_OK;
}
static int lv_skinps_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxc_skinps_get(), 1;
}

/*
 * kzpose: KzObject::UpdateMotion native (host/kzpose.c; level 2 when kzposefast
 * is on) or the game's (0 the game's whatever kzposefast says), the wrap set or
 * cleared between frames
 */
static int lv_kzpose_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	(void)l;
	if (kzpose_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no kz_pose wrap (recomp/meta/wii.json), or its constants differ"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_kzpose_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kzpose_get(), 1;
}
#if defined(FFXI_WII)
/*
 * fastsqrt: sqrtf and sqrt (the translation's fsqrt, the port's, xiwl's, libm's
 * own) by platforms/wii/fastsqrt.c's fast path or newlib's; the results are the
 * same bits either way
 */
static int lv_fastsqrt_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	if (fastsqrt_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "the dry check (FFXI_WII_FASTSQRT_DRY=1) holds it"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_fastsqrt_get(const struct Lever *l, double *v)
{
	return (void)l, *v = fastsqrt_get(), 1;
}
#endif
/*
 * ftolnat: _ftol (f_1031326c) as native code (host/ftol.c) or the translation's
 */
static int lv_ftolnat_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (ftol_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no ftol wrap (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_ftolnat_get(const struct Lever *l, double *v)
{
	return (void)l, *v = ftol_get(), 1;
}
/*
 * lookupneg: rt_lookup_any keeps the targets with no translation outside every
 * image (imports, thunks)
 */
static int lv_lookupneg_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	rt_lookup_neg = v != 0;
	return LV_OK;
}
static int lv_lookupneg_get(const struct Lever *l, double *v)
{
	return (void)l, *v = rt_lookup_neg, 1;
}
/*
 * x87cmp: a switch of the translation, not of the run (XI_RECOMP_X87CMP=0 when
 * tools/build_*.py translates turns it off; build.h's FFXI_X87CMP): the lever
 * tells which translation this is, and refuses the other value
 */
static int lv_x87cmp_get(const struct Lever *l, double *v)
{
	(void)l;
#if defined(FFXI_X87CMP)
	*v = 1;
#else
	*v = 0;
#endif
	return 1;
}
static int lv_x87cmp_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	double built = 0;
	lv_x87cmp_get(l, &built);
	if ((v != 0) == (built != 0))
		return LV_OK;
	return snprintf(
		       why, nwhy,
		       "a switch of the translation: this one was made %s the x87 compare fusion (XI_RECOMP_X87CMP=0 "
		       "at translation leaves it out; a DOL pair for the other)",
		       built ? "with" : "without"),
	       LV_NEVER;
}
/*
 * frcw, ftolsum (recompiler cuts): switches of the translation
 * (XI_RECOMP_FRCW=0, XI_RECOMP_FTOL=0 turn them off when tools/build_*.py
 * translates; build.h's FFXI_FRCW, FFXI_FTOLSUM): the levers tell which
 * translation this is, and refuse the other value
 */
static int lv_frcw_get(const struct Lever *l, double *v)
{
	(void)l;
#if defined(FFXI_FRCW)
	*v = 1;
#else
	*v = 0;
#endif
	return 1;
}
static int lv_frcw_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	double built = 0;
	lv_frcw_get(l, &built);
	if ((v != 0) == (built != 0))
		return LV_OK;
	return snprintf(
		       why, nwhy,
		       "a switch of the translation: this one was made %s the precision-control cut (XI_RECOMP_FRCW=0 leaves it out; no precision-control test; "
		       "a DOL pair for the other)",
		       built ? "with" : "without"),
	       LV_NEVER;
}
static int lv_rdk_get(const struct Lever *l, double *v)
{
	(void)l;
#if defined(FFXI_RDATA)
	*v = 1;
#else
	*v = 0;
#endif
	return 1;
}
static int lv_rdk_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	double built = 0;
	lv_rdk_get(l, &built);
	if ((v != 0) == (built != 0))
		return LV_OK;
	return snprintf(
		       why, nwhy,
		       "a switch of the translation: this one was made %s the read-only literals (XI_RECOMP_RDATA=0 leaves them out; x87 operands in the "
		       "image's read-only data as literals; a DOL pair for the other)",
		       built ? "with" : "without"),
	       LV_NEVER;
}
static int lv_ftolsum_get(const struct Lever *l, double *v)
{
	(void)l;
#if defined(FFXI_FTOLSUM)
	*v = 1;
#else
	*v = 0;
#endif
	return 1;
}
static int lv_ftolsum_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	double built = 0;
	lv_ftolsum_get(l, &built);
	if ((v != 0) == (built != 0))
		return LV_OK;
	return snprintf(
		       why, nwhy,
		       "a switch of the translation: this one was made %s the _ftol summary (XI_RECOMP_FTOL=0 leaves it out; a call of _ftol moving only "
		       "what it reads and changes; a DOL pair for the other)",
		       built ? "with" : "without"),
	       LV_NEVER;
}
/*
 * kzposefast: posing's level 2 (host/kzpose_fast.c, single precision, the PS2's
 * arithmetic) or level 1 / the game's as the kzpose lever says; the wrap set or
 * cleared between frames
 */
static int lv_kzposefast_set(const struct Lever *l, double v, char *why,
			     size_t nwhy)
{
	(void)l;
	if (kzpose_fast_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no kz_pose wrap (recomp/meta/wii.json), its constants differ, or no "
			       "memory for level 2's work"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_kzposefast_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kzpose_fast_get(), 1;
}
/*
 * mathfast: the matrix leaves (host/mathfast.c) native, or the game's
 * translations; the wraps set or cleared between frames
 */
static int lv_mathfast_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	if (mathfast_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no mat_mul, mat_rot_x/y/z and vec_xform wraps (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_mathfast_get(const struct Lever *l, double *v)
{
	return (void)l, *v = mathfast_get(), 1;
}
/*
 * kzdraw: KzObject::Draw (host/kzdraw.c) native or the game's; the wrap set or
 * cleared between frames
 */
static int lv_kzdraw_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	(void)l;
	if (kzdraw_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no kz_draw wrap or kzdraw_* addresses (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_kzdraw_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kzdraw_get(), 1;
}
/*
 * calclight: CalcLightMatrix (host/calclight.c) native or the game's; the wrap
 * set or cleared between frames
 */
static int lv_calclight_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l;
	int r = calclight_set(v != 0);
	if (r == -2)
		return snprintf(
			       why, nwhy,
			       "the dry check (FFXI_CALCLIGHT_DRY=1) holds it"),
		       LV_NEVER;
	if (r < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no calc_light wrap or calclight_* addresses (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_calclight_get(const struct Lever *l, double *v)
{
	return (void)l, *v = calclight_get(), 1;
}
/* kzdrawlights: the part loop's lights once an actor */
static int lv_kzdrawlights_set(const struct Lever *l, double v, char *why,
			       size_t nwhy)
{
	(void)l;
	if (kzdraw_lights_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no kz_draw wrap or kzdraw_* addresses (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_kzdrawlights_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kzdraw_lights_get(), 1;
}
/*
 * dispobj, dispobjcam: host/dispobj.inc's wraps of f_10095d80 and f_1008b170,
 * set or cleared between frames
 */
static int lv_dispobj_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	if ((l->id == 1 ? dispobjcam_set(v != 0) : dispobj_set(v != 0)) < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no PutDisplayList wraps (recomp/meta/wii.json dispobj_*)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_dispobj_get(const struct Lever *l, double *v)
{
#if defined(HAVE_DISPOBJ)
	return *v = l->id == 1 ? g_do_cam : g_do_on, 1;
#else
	return (void)l, (void)v, 0;
#endif
}
/* gxworld: stage Z2 paused (0: every instance DrawBGModel's own) or back (1) */
static int lv_gxworld_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (gxworld_pause(v == 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or the dry check (FFXI_GX_WORLD=1 arms it; FFXI_LEVERS or "
			       "FFXI_LEVER_AB naming gxworld sets it)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxworld_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxworld_on() && !gxworld_paused(), 1;
}

/*
 * zonecull: the zone's submeshes outside the view frustum not drawn
 * (host/gxworld.c)
 */
static int lv_zonecull_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	if (gxworld_cull_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot, or the dry check (stage Z2: FFXI_GX_WORLD=1; FFXI_LEVERS or FFXI_LEVER_AB "
			       "naming zonecull sets it)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_zonecull_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxworld_cull_get(), 1;
}

/*
 * zonegx: the zone natively into GX (host/zonegx.inc), from the next frame's
 * zone
 */
static int lv_zonegx_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	(void)l;
	if (gxworld_zonegx_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not in this build (the Wii's) or no memory for its recipes"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_zonegx_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxworld_zonegx_get(), 1;
}

/*
 * shadowrx: the ground shadow walked natively (host/gxshadow.inc) or the
 * game's; shadowrxmerge: an actor's meshes one draw (1) or a draw a mesh (0)
 */
static int lv_shadowrx_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	const int r = l->id ? gxshadow_merge_set(v != 0) : gxshadow_set(v != 0);
	if (r == -2)
		return snprintf(
			       why, nwhy,
			       "no guest memory for the merge's batch (110 KB)"),
		       LV_NEVER;
	if (r < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or no shadow_ground wrap in this build (FFXI_GX_SHADOWRX=1 arms it; "
			       "FFXI_LEVERS or FFXI_LEVER_AB naming it sets it)"),
		       LV_NEVER;
	return LV_OK;
}
#if defined(HAVE_GXSHADOW)
/* (what is so, not what was asked: the merge only with its batch) */
static int lv_shadowrx_get(const struct Lever *l, double *v)
{
	return *v = l->id ? gxshadow_merge_on() : gxshadow_on(), 1;
}
#else
static int lv_shadowrx_get(const struct Lever *l, double *v)
{
	return (void)l, (void)v, 0;
}
#endif
/*
 * shadowbox (F1): the ground shadow's box tests per mesh, as the PS2's
 * CheckShadowAreaBBX; 1 the y test (exact), 2 also the footprint (u, v) where
 * the device's state makes it exact (d3d8_shadow_cull_exact, else 1), 3 the
 * footprint whatever the state
 */
static int lv_shadowbox_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l;
	if (v != 0 && v != 1 && v != 2 && v != 3)
		return snprintf(
			       why, nwhy,
			       "0 (off), 1 (the y test, exact), 2 (the footprint too where exact) or 3 (always)"),
		       LV_NEVER;
	if (gxshadow_box_set((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or no shadow_ground wrap in this build (FFXI_GX_SHADOWRX=1 arms the "
			       "shadow's walk; shadowbox needs it: FFXI_LEVERS=shadowrx=1)"),
		       LV_NEVER;
	return LV_OK;
}
#if defined(HAVE_GXSHADOW)
static int lv_shadowbox_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxshadow_box_get(), 1;
}
#else
static int lv_shadowbox_get(const struct Lever *l, double *v)
{
	return (void)l, (void)v, 0;
}
#endif
/*
 * shadowz1: an actor's ground shadow as one external draw of the device's
 * (host/gxshadow.inc)
 */
static int lv_shadowz1_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	const int r = gxshadow_z1_set(v != 0);
	if (r == -2)
		return snprintf(why, nwhy, "no memory for the chain's staging"),
		       LV_NEVER;
	if (r < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or no shadow_ground wrap in this build (FFXI_GX_SHADOWZ1=1 arms it; "
			       "FFXI_LEVERS or FFXI_LEVER_AB naming it sets it)"),
		       LV_NEVER;
	return LV_OK;
}
#if defined(HAVE_GXSHADOW)
static int lv_shadowz1_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxshadow_z1_on(), 1;
}
#else
static int lv_shadowz1_get(const struct Lever *l, double *v)
{
	return (void)l, (void)v, 0;
}
#endif
/*
 * charssil: the player's silhouette pass in stage B (host/gxchars.c b_sil_run)
 */
static int lv_charssil_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	if (gxchars_sil_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or no stage B or no chars_b_sil_* addresses in this build "
			       "(FFXI_GX_CHARS=2 arms stage B; FFXI_LEVERS or FFXI_LEVER_AB naming charssil sets it, "
			       "on the Wii)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_charssil_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxchars_sil_get(), 1;
}
/*
 * palskin: stage B's meshes skinned by GX's matrix palette (1) or by the
 * processor (0), between frames
 */
static int lv_palskin_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l;
	if (v != 0 && v != 1)
		return snprintf(
			       why, nwhy,
			       "0 (the processor's skin) or 1 (GX's matrix palette)"),
		       LV_NEVER;
	if (gxchars_palskin_set(v != 0) < 0)
		return snprintf(
			       why, nwhy,
			       "not armed at boot (FFXI_GX_PALSKIN=1 with stage B, FFXI_GX_CHARS=2, on the Wii's back end; "
			       "FFXI_LEVERS or FFXI_LEVER_AB naming palskin arms it)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_palskin_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxchars_palskin_get(), 1;
}
/* gxcharsb: stage A (1) or stage B (2) of the characters, one boot */
static int lv_gxcharsb_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l;
	if (v != 1 && v != 2)
		return snprintf(why, nwhy, "1 (stage A) or 2 (stage B)"),
		       LV_NEVER;
	if (gxchars_stage((int)v) < 0)
		return snprintf(
			       why, nwhy,
			       "not set up at boot, or no stage B in this build (FFXI_GX_CHARS=2 arms it; FFXI_LEVERS "
			       "or FFXI_LEVER_AB naming gxcharsb sets it, on the Wii)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_gxcharsb_get(const struct Lever *l, double *v)
{
	return (void)l, *v = gxchars_stage_get(), 1;
}

/*
 * ---- PS2 engine behaviours (host/ps2eng.inc), runtime when built ----
 * Each switch's hook or wrap is set or cleared with its flag; ps2_frame
 * (MainFlow's call of YmTask::SysIdle, 0x10011ca2) is set once any is on and
 * stays (it finds the player and their target, rolls the counts, logs [ps2eng]
 * lines).
 */
#if defined(HAVE_PS2ENG_FRAME)
static void lv_pe_frame(void)
{
	g_pe_any = 1, rt_hook_ps2_frame = ps2_frame;
}
#endif
#if defined(HAVE_PS2ENG_POSE)
static int lv_pose_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	g_pose_on = v != 0, rt_wrap_pose = g_pose_on ? pe_pose : NULL;
	lv_pe_frame();
	return LV_OK;
}
static int lv_pose_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_pose_on, 1;
}
#endif
#if defined(HAVE_PS2ENG_BUDGET)
static int lv_fxbudget_set(const struct Lever *l, double v, char *why,
			   size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	g_budget_on = v != 0;
	rt_wrap_fx_elem_alloc = g_budget_on ? pe_fx_elem_alloc : NULL,
	rt_wrap_fx_generate = g_budget_on ? pe_fx_generate : NULL;
	lv_pe_frame();
	return LV_OK;
}
static int lv_fxbudget_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_budget_on, 1;
}
#endif
#if defined(HAVE_PS2ENG_MAGIC)
static int lv_magicskip_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	g_magic_on = v != 0;
	if (g_magic_on)
		pe_pressure_setup();
	rt_hook_magic_skip = g_magic_on ? pe_magic : NULL;
	lv_pe_frame();
	return LV_OK;
}
static int lv_magicskip_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_magic_on, 1;
}
#endif
#if defined(HAVE_PS2ENG_FX)
static int lv_fxdensity_set(const struct Lever *l, double v, char *why,
			    size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	g_fx_on = v != 0;
	if (g_fx_on)
		pe_pressure_setup();
	else
		g_fx_factor = 1.0f;
	rt_wrap_fx_density = g_fx_on ? pe_fx_density : NULL;
	lv_pe_frame();
	return LV_OK;
}
static int lv_fxdensity_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_fx_on, 1;
}
#endif
#if defined(HAVE_PS2ENG_OPENS)
static int lv_opens_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	int n;
	(void)l;
	LV_RANGE(0, 1000);
	g_opens.budget = n, rt_hook_opens_gate = n ? pe_opens_gate : NULL;
	lv_pe_frame();
	return LV_OK;
}
static int lv_opens_get(const struct Lever *l, double *v)
{
	return (void)l, *v = g_opens.budget, 1;
}
#endif
/*
 * kmitem, name2 and envget: the census smalls as native code (host/uifast.c,
 * host/envfast.c) or the game's
 */
static int lv_smalls_why(int r, const char *what, char *why, size_t nwhy)
{
	if (r == -2)
		return snprintf(why, nwhy,
				"the dry check (FFXI_%s_DRY=1) holds it", what),
		       LV_NEVER;
	if (r < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no wrap for it (recomp/meta/wii.json)"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_kmitem_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	return (void)l, lv_smalls_why(kmitem_set(v != 0), "KMITEM", why, nwhy);
}
static int lv_kmitem_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kmitem_get(), 1;
}
static int lv_kmgate_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	return (void)l, lv_smalls_why(kmgate_set(v != 0), "KMITEM", why, nwhy);
}
static int lv_kmgate_get(const struct Lever *l, double *v)
{
	return (void)l, *v = kmgate_get(), 1;
}
static int lv_name2_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	return (void)l, lv_smalls_why(name2_set(v != 0), "NAME2", why, nwhy);
}
static int lv_name2_get(const struct Lever *l, double *v)
{
	return (void)l, *v = name2_get(), 1;
}
static int lv_envget_set(const struct Lever *l, double v, char *why,
			 size_t nwhy)
{
	return (void)l, lv_smalls_why(envfast_set(v != 0), "ENVGET", why, nwhy);
}
static int lv_envget_get(const struct Lever *l, double *v)
{
	return (void)l, *v = envfast_get(), 1;
}
/*
 * nui (the interface natively into GX, runtime/portable/gfx/gx_nui.c): the
 * writers' quads straight into GX from the next frame
 */
#if defined(FFXI_WII)
static int lv_nui_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (!(v == 0 || v == 1))
		return snprintf(why, nwhy, "0 or 1"), LV_NEVER;
	if (nui_set_switch(v != 0) < 0)
		return snprintf(why, nwhy, "not in this build"), LV_NEVER;
	return LV_OK;
}
static int lv_nui_get(const struct Lever *l, double *v)
{
	return (void)l, *v = nui_get_switch(), 1;
}
#endif
/*
 * uipkt (host/uipkt.c): the interface's sprites and glyphs as native writers, 2
 * with the key checked
 */
static int lv_uipkt_set(const struct Lever *l, double v, char *why, size_t nwhy)
{
	(void)l;
	if (!(v == 0 || v == 1 || v == 2))
		return snprintf(why, nwhy, "0, 1 or 2"), LV_NEVER;
	const int r = uipkt_set((int)v);
	if (r == -2)
		return snprintf(why, nwhy,
				"the dry check (FFXI_UI_PKT_DRY=1) holds it"),
		       LV_NEVER;
	if (r < 0)
		return snprintf(
			       why, nwhy,
			       "this build has no wraps for it (recomp/meta/wii.json), or its image is not the one the native code was written for"),
		       LV_NEVER;
	return LV_OK;
}
static int lv_uipkt_get(const struct Lever *l, double *v)
{
	return (void)l, *v = uipkt_get(), 1;
}
#if defined(HAVE_RESFREE) && defined(HAVE_PS2ENG_FRAME)
/*
 * resfree: a resource freed at its last release (host/resfree.inc)
 */
static int lv_resfree_set(const struct Lever *l, double v, char *why,
			  size_t nwhy)
{
	(void)l, (void)why, (void)nwhy;
	resfree_set(v != 0);
	if (v != 0)
		lv_pe_frame();
	return LV_OK;
}
static int lv_resfree_get(const struct Lever *l, double *v)
{
	return (void)l, *v = resfree_wanted(), 1;
}
#endif

/* ---- the registry ---- */
static int lv_pattern(const char *name, struct Lever *out)
{
	if (!strncmp(name, "cfg", 3) && name[3]) {
		char *end;
		long id = strtol(name + 3, &end, 10);
		if (*end || id < 0 || id >= 300)
			return 0;
		out->id = (int)id, out->kind = LV_RUNTIME,
		out->set = lv_cfg_set, out->get = lv_cfg_get;
		out->desc =
			"a Config value, set as the Config menu does and held by the PS2 profile (modern.c)";
		out->def = "the profile's or the character's";
		/*
		 * how long a change takes to settle: 58 (a shadow target made
		 * or dropped: unverified whether at once), 59 (the effects
		 * alive for seconds), 62 (models coming into range, loads), 60
		 * (the actors drawn); 165 reloads every player's equipment
		 * (seconds of loads, the Data heap churned): set once, never
		 * swapped by an A/B
		 */
		out->settle_s = id == 58 || id == 59 || id == 60 || id == 62 ?
					4.0f :
					0.0f;
		out->ab = id == 165 ? LV_AB_NO : LV_AB_OK;
		/*
		 * the PS2's: 62 = 25 draws to the zone's clip range itself
		 * ((25+25)*0.02 = 1; the PS2 had no option), 64 = 3 no
		 * animation LOD (0x10457db0 = 3 - v = 0), 63 = 1 no footstep
		 * effects and 200 = 0 no blur (Windows' options), 58 = 0 the
		 * blob under each character and the player's own projected one
		 * (the PS2's; 1 none, 2 High)
		 */
		static const short PS2_CFG[][2] = {
			{ 62, 25 }, { 64, 3 }, { 63, 1 }, { 200, 0 }, { 58, 0 }
		};
		out->on = NAN;
		for (size_t i = 0; i < sizeof(PS2_CFG) / sizeof(PS2_CFG[0]);
		     ++i)
			if (PS2_CFG[i][0] == id)
				out->on = PS2_CFG[i][1];
		return 1;
	}
	if (!strncmp(name, "gx.", 3) && name[3] && strlen(name + 3) < 24) {
		snprintf(out->key, sizeof(out->key), "%s", name + 3);
		out->kind = LV_RUNTIME, out->set = lv_gx_set,
		out->get = lv_gx_get, out->on = 1;
		out->desc =
			"a device switch of FFXI_GX_STEP's (gfx_gx.c), set at the next present";
		out->def = "the build's, or its FFXI_GX_* variable's";
#if defined(FFXI_WII)
		/*
		 * (a name the device does not know is no lever: a typo would be
		 * an arm that does nothing)
		 */
		unsigned int kind;
		if (gfx_gx_lever_info(out->key, &kind, NULL) < 0)
			return 0;
		if (kind &
		    4u) /* (GX_SW_NUM: a number, its value named in the A/B) */
			out->on = NAN;
		if (kind & 2u) /* (GX_SW_EVENT) */
			out->ab = LV_AB_NO;
		/* (GX_SW_SLOW: a cache's contents, textures given back) */
		else if (kind & 1u)
			out->settle_s = 4.0f;
#endif
		return 1;
	}
	if (!strncmp(name, "env.", 4) && name[4] &&
	    strlen(name + 4) < sizeof(out->key)) {
		snprintf(out->key, sizeof(out->key), "%s", name + 4);
		out->kind = LV_BOOT, out->env = out->key, out->on = NAN;
		out->desc = "an environment variable, set at the start";
		out->def = "unset";
		return 1;
	}
	return 0;
}

static void lv_registry(void)
{
	struct LvReg *r = &g_lv;
	memset(r, 0, sizeof(*r));
	r->pattern = lv_pattern;
	/*
	 * (the last three: LV_AB_*, the settle and the period an A/B with it
	 * needs at least, in seconds)
	 */
	const struct Lever fixed[] = {
		/*
		 * (lod: pages evicted under the game's pick fault back in for a
		 * while after: a long settle and window)
		 */
		/*
		 * (back, every entry and list made again within the build
		 * budget: a settle of a few seconds)
		 */
		/*
		 * (dispobj: the actors past the cap are deleted and made again
		 * by the game's own code: about 6 s to settle)
		 */
		/*
		 * (nothing kept to make again: the game's caches are what
		 * either way left; a short settle)
		 */
		/*  */
		{ "chars", NULL,
		  "n: the character cap held at n (nominal and floor n; the PS2's floor 15); 0 not held, the "
		  "build's adaptive cap (nominal and floor as they were)",
		  LV_RUNTIME,
		  "0: nominal 24, floor 15, by the pager "
		  "(the Wii)",
		  1, 0, 15, NULL, NULL, lv_chars_set, lv_chars_get, 2, "",
		  LV_AB_OK, 3.0f, 0 },
		{ "charsmax", NULL,
		  "the character cap's nominal (FFXI_WII_CHARS_MAX; 0 Config 60's)",
		  LV_RUNTIME, "15 (the Wii)", 0, 0, 15, NULL, NULL,
		  lv_chars_set, lv_chars_get, 0, "", LV_AB_OK, 3.0f, 0 },
		{ "charsmin", NULL,
		  "the character cap's floor (FFXI_WII_CHARS_MIN)", LV_RUNTIME,
		  "15", 0, 0, 15, NULL, NULL, lv_chars_set, lv_chars_get, 1, "",
		  LV_AB_OK, 3.0f, 0 },
		{ "nearfirst", NULL,
		  "1: the actor list sorted nearest first each frame, so the cap keeps the nearest (the PS2's "
		  "DISPBUFF)",
		  LV_RUNTIME, "1 on the Wii (FFXI_NEARFIRST=0 off)", 1, 0, 1,
		  NULL, NULL, lv_near_set, lv_near_get, 0, "", LV_AB_OK, 2.0f,
		  0 },
		{ "lod", NULL,
		  "map LOD: 1 near models everywhere, 2 near where drawn, 0 the game's pick (the PS2's GetModelLOD)",
		  LV_RUNTIME,
		  "0 on the Wii (the PS2's pick,; --lod near the old), 1 elsewhere (--lod near)",
		  0, 1, 0, NULL, NULL, lv_lod_set, lv_lod_get, 0, "", LV_AB_OK,
		  6.0f, 16.0f },
		{ "divisor", NULL,
		  "the frame-rate divisor: 60 / n fps at most (2: the PS2's 30; 0 uncapped)",
		  LV_RUNTIME, "1 (the Wii)", 0, 1, 2, NULL, NULL,
		  lv_divisor_set, lv_divisor_get, 0, "", LV_AB_OK, 0, 0 },
		{ "drawk", NULL,
		  "a factor on the world's draw distance, over the game's (Config 62's)",
		  LV_RUNTIME, "1", 0, 1, NAN, NULL, NULL, lv_drawk_set,
		  lv_drawk_get, 0, "", LV_AB_OK, 3.0f, 0 },
		{ "drawk_chars", NULL,
		  "a factor on the characters' draw distance, over the game's",
		  LV_RUNTIME, "1", 0, 1, NAN, NULL, NULL, lv_drawk_set,
		  lv_drawk_get, 1, "", LV_AB_OK, 3.0f, 0 },
		{ "gxchars", NULL,
		  "1: characters skinned here and drawn from our arrays (stage A, or stage B under FFXI_GX_CHARS=2 "
		  "or the gxcharsb lever); 0 paused, the game's way (its cache, ring and hook kept: not FFXI_GX_CHARS=0; back, "
		  "every mesh made again at once)",
		  LV_RUNTIME, "1 on the Wii, else 0 (FFXI_GX_CHARS)", 1, 0, 1,
		  "FFXI_GX_CHARS", "1", lv_gxchars_set, lv_gxchars_get, 0, "",
		  LV_AB_OK, 4.0f, 0 },
		{ "gxcharsb", NULL,
		  "2: characters' streams walked here, a group packet a segment (stage B); 1 stage A (the "
		  "game's draw with our arrays)",
		  LV_RUNTIME, "2 (FFXI_GX_CHARS)", 1, 1, 2, "FFXI_GX_CHARS",
		  "2", lv_gxcharsb_set, lv_gxcharsb_get, 0, "", LV_AB_OK, 4.0f,
		  0 },
		{ "gxzone", NULL,
		  "1: the zone's draws kept as display lists of their vertices and called (stage Z1); 0 paused, every "
		  "zone draw the old path (its entries and lists given up, the watch kept: not FFXI_GX_ZONE=0)",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_ZONE)", 1, 0, 1,
		  "FFXI_GX_ZONE", "1", lv_gxzone_set, lv_gxzone_get, 0, "",
		  LV_AB_OK, 3.0f, 0 },
		{ "kzpose", NULL,
		  "1: KzObject::UpdateMotion (the actors' posing) as native code (level 2 when kzposefast is "
		  "1); 0 the game's translation, whatever kzposefast says",
		  LV_RUNTIME, "1 on the Wii (FFXI_KZPOSE)", 1, 0, 1, NULL, NULL,
		  lv_kzpose_set, lv_kzpose_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "kzposefast", NULL,
		  "1: the actors' posing natively in single precision, as the PS2's VU0 (level 2, not "
		  "bit-exact; the dry check FFXI_KZPOSE_DRY=2 bounds it; native even with kzpose not set, not once kzpose is set to 0); "
		  "0 level 1 or the game's, as the kzpose lever says",
		  LV_RUNTIME, "1 on the Wii (FFXI_KZPOSE=2, the default there)",
		  1, 0, 1, NULL, NULL, lv_kzposefast_set, lv_kzposefast_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "mathfast", NULL,
		  "1: the game's 4x4 product, its three turns and its vector transform (f_10027d10, f_10027b80, "
		  "f_10027bd0, f_10027c20, f_10028170) as native code, the same bits; 0 the game's translations (a dry check, "
		  "FFXI_MATHFAST_DRY=1, holds the wraps)",
		  LV_RUNTIME, "1 on the Wii (FFXI_MATHFAST=0 off), 0 elsewhere",
		  1, 0, 1, NULL, NULL, lv_mathfast_set, lv_mathfast_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "kzdraw", NULL,
		  "1: KzObject::Draw (f_1002b6e0, its part loop and each part's lights) as native code, the device calls made "
		  "directly, the same calls in the same order; 0 the game's translation (a dry check, FFXI_KZDRAW_DRY=1, holds the wrap)",
		  LV_RUNTIME, "0 (FFXI_KZDRAW)", 1, 0, 1, NULL, NULL,
		  lv_kzdraw_set, lv_kzdraw_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "kzdrawlights", NULL,
		  "1: with kzdraw on, an actor's lights set once before its first part and turned off once after its "
		  "last, as the PS2's MakePacketParam puts them in one packet, not each part (the device's state at each mesh draw is the "
		  "same unless a mesh draw sets a light of its own: the character draw does); 0 each part's own, the game's",
		  LV_RUNTIME, "0 (FFXI_KZDRAW_LIGHTS)", 1, 0, 1, NULL, NULL,
		  lv_kzdrawlights_set, lv_kzdrawlights_get, 0, "", LV_AB_OK,
		  1.0f, 0 },
		{ "calclight", NULL,
		  "1: CalcLightMatrix (f_100cb4e0: the actor's five light records ranked and lerped, the four device "
		  "light slots, the top light, the ambient, the fog, the target flash and the three fog render states) as native code, "
		  "in the x87's order and roundings; 0 the game's. FFXI_CALCLIGHT_DRY=1 runs both on every call and compares "
		  "([calclight] line)",
		  LV_RUNTIME, "0 (FFXI_CALCLIGHT)", 1, 0, 1, "FFXI_CALCLIGHT",
		  NULL, lv_calclight_set, lv_calclight_get, 0, "", LV_AB_OK,
		  1.0f, 0 },
		{ "dispobj", NULL,
		  "1: PutDisplayList's object cap (f_10095d80) the PS2's DISPOBJMAX (chars_cap's value, 15 on the Wii) "
		  "in place of the game's 50: the buffers past it lose their actor object (no OnMove, OnDraw or name); 0 the game's",
		  LV_RUNTIME, "1 on the Wii (FFXI_DISPOBJ=0 off), 0 elsewhere",
		  1, 0, 1, NULL, NULL, lv_dispobj_set, lv_dispobj_get, 0, "",
		  LV_AB_OK, 6.0f, 0 },
		{ "dispobjcam", NULL,
		  "1: the buckets' origin the camera's eye (the PS2's CameraPos), 0 the player's place (the game's)",
		  LV_RUNTIME, "0 (FFXI_DISPOBJCAM)", 1, 0, 1, NULL, NULL,
		  lv_dispobj_set, lv_dispobj_get, 1, "", LV_AB_OK, 6.0f, 0 },
		{ "gxworld", NULL,
		  "1: the zone's instances drawn from the host, DrawBGModel's body after its pick done here "
		  "(stage Z2; its draws through Z1's lists when gxzone is on); 0 paused, DrawBGModel's own",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_WORLD)", 1, 0, 1,
		  "FFXI_GX_WORLD", "1", lv_gxworld_set, lv_gxworld_get, 0, "",
		  LV_AB_OK, 2.0f, 0 },
		{ "shadowrx", NULL,
		  "1: the characters' ground shadow (f_101865b0, the PC's KO_ShadowMapping) walked and projected "
		  "natively, its device calls from the host; 0 the game's",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_SHADOWRX=0 off), 0 elsewhere", 1, 0, 1,
		  "FFXI_GX_SHADOWRX", "1", lv_shadowrx_set, lv_shadowrx_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "shadowrxmerge", NULL,
		  "1: under shadowrx, an actor's ground shadow one draw of the device (its 110 KB batch had "
		  "when first set); 0 a draw a mesh, as the game",
		  LV_RUNTIME, "0 (FFXI_GX_SHADOWRX_MERGE)", 1, 0, 1,
		  "FFXI_GX_SHADOWRX", "1", lv_shadowrx_set, lv_shadowrx_get, 1,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "charsresend", NULL,
		  "1: a character's draw sends its whole state to GX, every device shadow forgotten first "
		  "(lights, material, channels, layout, matrices, TEV, raster, texture binds, TLUTs; stage B: a group's first "
		  "after a material record; the PS2's group packet); 2 GX's texture and vertex caches emptied too; 0 what GX "
		  "is thought to hold skipped",
		  LV_RUNTIME, "0 (FFXI_GX_CHARS_RESEND)", 1, 0, 1, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "charsresend", LV_AB_OK, 1.0f, 0 },
		{ "texevict", NULL,
		  "1: textures drawn in this frame or the last not given back for a texture's copy, a copy "
		  "without room made in an overflow from MEM2 (FFXI_GX_TEXOVER_KB, 512; never past MEM2's last "
		  "FFXI_GX_TEXOVER_FLOOR_KB, 2048), given back when turned off; 0 the frame's own given back as before",
		  LV_RUNTIME, "0 (FFXI_GX_TEXEVICT)", 1, 0, 1, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "texevict", LV_AB_OK, 4.0f, 0 },
		{ "tevregsync", NULL,
		  "1: GX_PixModeSync before a TEV program's register preloads (the console latched a wrong "
		  "REG2 for some pixel lanes when a load met pixels in flight: the crowd's teal and red characters); "
		  "2 GX_DrawDone there (diagnostic); 0 none",
		  LV_RUNTIME, "1 (FFXI_GX_TEVREGSYNC)", 1, 0, 1, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "tevregsync", LV_AB_OK, 1.0f, 0 },
#if defined(HAVE_PS2ENG_POSE)
		{ "pose", NULL,
		  "1: actors not drawn are not posed (the PS2 posed in OnDraw only)",
		  LV_RUNTIME,
		  "1 on the Wii, POSENEAR 0 (FFXI_PS2_POSE; elsewhere FFXI_PS2_ENGINE=1: 1)",
		  1, 0, 1, NULL, NULL, lv_pose_set, lv_pose_get, 0, "",
		  LV_AB_OK, 2.0f, 0 },
#else
		{ "pose", NULL,
		  "1: actors not drawn are not posed (host/ps2eng.inc not in this build: FFXI_PS2_POSE at boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_POSE", NULL, NULL, NULL,
		  0, "", LV_AB_OK, 0, 0 },
#endif
	/*
	 * (the PS2 engine levers: effects alive for seconds, opens waited for
	 * draining after: a long settle)
	 */
#if defined(HAVE_PS2ENG_BUDGET)
		{ "fxbudget", NULL,
		  "1: effects in a budget, no spawns once they fall into the Data heap",
		  LV_RUNTIME, "0 (FFXI_PS2_FXBUDGET; FFXI_PS2_ENGINE=1: 1)", 1,
		  0, 1, NULL, NULL, lv_fxbudget_set, lv_fxbudget_get, 0, "",
		  LV_AB_OK, 4.0f, 0 },
#else
		{ "fxbudget", NULL,
		  "1: effects in a budget (host/ps2eng.inc not in this build: FFXI_PS2_FXBUDGET at boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_FXBUDGET", NULL, NULL,
		  NULL, 0, "", LV_AB_OK, 0, 0 },
#endif
#if defined(HAVE_PS2ENG_MAGIC)
		{ "magicskip", NULL,
		  "1: others' spells on others not shown under pressure (UseMagic's magic skip)",
		  LV_RUNTIME, "0 (FFXI_PS2_MAGICSKIP; FFXI_PS2_ENGINE=1: 1)", 1,
		  0, 1, NULL, NULL, lv_magicskip_set, lv_magicskip_get, 0, "",
		  LV_AB_OK, 4.0f, 0 },
#else
		{ "magicskip", NULL,
		  "1: the magic skip (host/ps2eng.inc not in this build: FFXI_PS2_MAGICSKIP at boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_MAGICSKIP", NULL, NULL,
		  NULL, 0, "", LV_AB_OK, 0, 0 },
#endif
#if defined(HAVE_PS2ENG_FX)
		{ "fxdensity", NULL,
		  "1: Config 59's effect density scaled down by the pressure",
		  LV_RUNTIME, "0 (FFXI_PS2_FXDENSITY; FFXI_PS2_ENGINE=1: 1)", 1,
		  0, 1, NULL, NULL, lv_fxdensity_set, lv_fxdensity_get, 0, "",
		  LV_AB_OK, 4.0f, 0 },
#else
		{ "fxdensity", NULL,
		  "1: effect density by load (host/ps2eng.inc not in this build: FFXI_PS2_FXDENSITY at boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_FXDENSITY", NULL, NULL,
		  NULL, 0, "", LV_AB_OK, 0, 0 },
#endif
#if defined(HAVE_PS2ENG_OPENS)
		{ "opens", NULL,
		  "n: resource opens a frame (1 the PS2's; 0 off)", LV_RUNTIME,
		  "0 (FFXI_PS2_OPENS; FFXI_PS2_ENGINE=1: 1)", 1, 0, 1, NULL,
		  NULL, lv_opens_set, lv_opens_get, 0, "", LV_AB_OK, 5.0f,
		  12.0f },
#else
		{ "opens", NULL,
		  "n: resource opens a frame (host/ps2eng.inc not in this build: FFXI_PS2_OPENS at boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_OPENS", NULL, NULL, NULL,
		  0, "", LV_AB_OK, 0, 0 },
#endif
#if defined(FFXI_WII)
		/*
		 * (nothing kept: a run is the device's answer draw by draw; no
		 * settle beyond a frame's)
		 */
		{ "fastsqrt", NULL,
		  "1: sqrtf and sqrt (the translation's fsqrt, the port's, xiwl's, libm's own) by frsqrte, "
		  "Newton-Raphson and an exact check (platforms/wii/fastsqrt.c), the same bits; 0 newlib's bit loops",
		  LV_RUNTIME, "1 on the Wii (FFXI_WII_FASTSQRT=0 off)", 1, 0, 1,
		  "FFXI_WII_FASTSQRT", "0", lv_fastsqrt_set, lv_fastsqrt_get, 0,
		  "", LV_AB_OK, 0.5f, 0 },
		{ "gxzone3", NULL,
		  "1: a zone draw whose state is the last one's but for its world (and its textures) run again by "
		  "the device, only the matrices sent (stage Z3, under gxzone and gxworld); 0 paused, every zone draw begun",
		  LV_RUNTIME, "0 (FFXI_GX_ZONE3)", 1, 0, 1, "FFXI_GX_ZONE3",
		  "1", lv_gxzone3_set, lv_gxzone3_get, 0, "", LV_AB_OK, 1.0f,
		  0 },
		{ "layout", NULL,
		  "1: this DOL's .text in a console profile's order (tools/wii_layout.py); read only: the link "
		  "decides it (build_wii.py host --layout or XI_WII_LAYOUT), an A/B is two DOLs",
		  LV_RUNTIME, lv_layout_def(lv_layout_tag()), 1, 0, 1, NULL,
		  NULL, lv_layout_set, lv_layout_get, 0, "", LV_AB_NO, 0, 0 },
#endif
		/*  */
		{ "ps2", NULL,
		  "the PS2 client's limits as the defaults (Data heap, Config profile, cap)",
		  LV_BOOT, "1 (the Wii)", 1, 0, 1, "FFXI_PS2", NULL, NULL, NULL,
		  0, "", LV_AB_OK, 0, 0 },
		{ "charcap", NULL,
		  "the character cap's rule: 0 off (Config 60), 1 the pager's (the Wii), 2 the PS2's heap rule",
		  LV_BOOT, "1 (the Wii)", 0, 0, 2, "FFXI_WII_CHARCAP", NULL,
		  NULL, NULL, 0, "", LV_AB_OK, 0, 0 },
		{ "discard", NULL,
		  "1: the freed heap blocks' pages discarded, not written to the card (the PS2's heap reuse), with the "
		  "zone-change visitor's hooks (host64.c mcb_visit); count and check: FFXI_LEVERS=env.FFXI_WII_DISCARD=check",
		  LV_BOOT, "0 (opt-in)", 1, 0, 1, "FFXI_WII_DISCARD", NULL,
		  NULL, NULL, 0, "", LV_AB_OK, 0, 0 },
		{ "clean", NULL,
		  "n: the pager's write-behind cleaner keeps the changed pages of the n frames after the clock's hand "
		  "written to the swap file ahead of it, so that a fault finds clean victims (256 to 512; the "
		  "Wii's kept swap file only); 0 off",
		  LV_BOOT, "256 (FFXI_WII_CLEAN=0 off)", 0, 0, 256,
		  "FFXI_WII_CLEAN", NULL, NULL, NULL, 0, "", LV_AB_OK, 0, 0 },
		{ "datamb", NULL,
		  "the Data heap in MB (0 the game's 64; the PS2's 19.44 hangs this client)",
		  LV_BOOT, "28 (the Wii)", 0, 0, 28, "FFXI_POOL_DATA_MB", NULL,
		  NULL, NULL, 0, "", LV_AB_OK, 0, 0 },
		{ "shadowbox", NULL,
		  "1: under shadowrx, a ground-shadow mesh whose box lies where the shadow's fade is 0 not walked "
		  "(the y test of the PS2's CheckShadowAreaBBX, exact); 2: also one wholly outside the footprint in u or v, where "
		  "the device's state makes that exact (clamped onto edge texels of 0, no alpha or stencil write: "
		  "[gxshadow] footprint line), else as 1; 3: the footprint whatever the state (not exact if the texture's "
		  "address mode wraps); 0 every mesh",
		  LV_RUNTIME,
		  "3 on the Wii, the PS2's rule (FFXI_GX_SHADOWBOX=0 off, 2 the exact gate), 0 elsewhere",
		  1, 0, 2, "FFXI_GX_SHADOWBOX", NULL, lv_shadowbox_set,
		  lv_shadowbox_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "lightcache", NULL,
		  "1: a light's camera-space position, direction and cone cosines made once for its and the "
		  "VIEW's generation (d3d8.c build_draw; the device's lamps_of) instead of an xform, a sqrt and two cos a light a "
		  "draw (the PS2 normalises a light once an actor); 0 every draw",
		  LV_RUNTIME, "1 on the Wii (FFXI_LIGHTCACHE=0 off)", 1, 0, 1,
		  NULL, NULL, lv_lightcache_set, lv_lightcache_get, 0, "",
		  LV_AB_OK, 0, 0 }, /* (default 1 on the Wii) */
#if defined(FFXI_WII)
		/*
		 *
		 */
		{ "gxzone4", NULL,
		  "1 (2: the same here): a zone draw whose key (the packet's state, the entry, the switches) has a "
		  "record kept (the TEV program, the textures, the raster, the layout by value) runs as that record replayed, its "
		  "matrices, fog planes and lights the draw's, then its list called (the PS2's DMA CALL of a prebuilt packet); "
		  "0 paused, every zone draw the old path, the records kept",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_ZONE4)", 1, 0, 2,
		  "FFXI_GX_ZONE4", "1", lv_gxzone4_set, lv_gxzone4_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
#endif
		/*
		 *
		 */
		{ "skinps", NULL,
		  "1: gxc_skin (the characters' skin, stage A and B) in the Broadway's paired singles, two floats a "
		  "multiply-add, the output's lines zeroed in the cache (dcbz) and the input asked for ahead (dcbt); within a few ulps "
		  "of the scalar (fused sums); 0 the scalar",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_SKINPS=0 off; needs the characters on GX)",
		  1, 0, 1, NULL, NULL, lv_skinps_set, lv_skinps_get, 0, "",
		  LV_AB_OK, 0, 0 },
		{ "charssil", NULL,
		  "1: under stage B, the player's silhouette pass (the projected shadow: shadow mode 1, distance "
		  "under 4, the model's target) made here, Begin and End once a mesh and each segment's ops one group into the "
		  "shadow target, so the player's meshes are walked by stage B; 0 the mesh and its silhouette left to stage A "
		  "(b_why 3)",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_CHARS_SIL=0 off)", 1, 0, 1,
		  "FFXI_GX_CHARS_SIL", NULL, lv_charssil_set, lv_charssil_get,
		  0, "", LV_AB_OK, 1.0f, 0 },
#if defined(FFXI_WII)
		{ "lampsgx", NULL,
		  "1: a projection with a constant x, y offset (p12, p13 of the Direct3D matrix) fitted to GX's: "
		  "the offset a rigid shift of the eye space and of GX's point lights, so the zone's lamp draws (the point-eye "
		  "refusals, 73 a frame) are lit by GX, list draws and Z4 candidates, not per vertex by the processor; also a "
		  "right-handed projection (p11 < 0, the console's: GX's eye space the camera's unnegated); 0 refused as before",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_LAMPSGX=0 off)", 1, 0, 1,
		  NULL, NULL, lv_gx_set, lv_gx_get, 0, "lampsgx", LV_AB_OK,
		  1.0f, 0 },
		{ "pointvtx", NULL,
		  "1: a point light whose attenuation sum is 0 at the nearest distance of the draw's BOX (a lamp "
		  "model's own box holds its light, a0 0: light.c's point-atten refusal) is taken at the nearest distance of the "
		  "draw's VERTICES where they are in hand (the vertex buffer's arrays, the fetched vertices): Direct3D's and GX's "
		  "attenuation are one 1 / sum at every vertex whose sum is above 0, and the sum never falls with the distance, so "
		  "the draw goes to GX's lights as any lamp draw (the pointlit tolerance still applies); 2 the dry check: "
		  "decided as before, the draws the rule would take counted and their vertices' sums checked (pv_dry_bad stays 0); "
		  "0 the box alone",
		  LV_RUNTIME, "0 (FFXI_GX_POINTVTX)", 0, 0, 2, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "pointvtx", LV_AB_OK, 1.0f, 0 },
		{ "prolitlog", NULL,
		  "1: the processor-lit draws counted by reason (log only, a `[gx] prolit` line with "
		  "FFXI_GX_LOG): the microseconds lighting took, point-atten's lights by the box's and the nearest vertex's "
		  "distance, bright-inexact's clamped vertices, how often the lighting's inputs repeat from one frame to the "
		  "next (the hit rate); the first draws of each logged once; 0 not counted",
		  LV_RUNTIME, "0 (FFXI_GX_PROLITLOG)", 0, 0, 1, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "prolitlog", LV_AB_OK, 1.0f, 0 },
		{ "drawkinds", NULL,
		  "1: the draws the back end is given counted by kind (zone, characters, shadow, UI quads, names, "
		  "effects, sky, other), a frame, in one `[gx] kinds` line every 2 s with FFXI_GX_LOG: the marks the draws carry "
		  "(a character mesh's, the shadow's and zone's packets) and, for the others, the guest stack's frames (d3d8.c: the "
		  "names', effects', sky's, interface's and zone's code); log only, a stack read a draw "
		  "(about 1,000 a frame) the cost; 0 not counted",
		  LV_RUNTIME, "0 (FFXI_GX_DRAWKINDS)", 0, 0, 1, NULL, NULL,
		  lv_gx_set, lv_gx_get, 0, "drawkinds", LV_AB_OK, 1.0f, 0 },
		{ "z4key", NULL,
		  "1: Z4's key leaves out the values the draw's state does not read (the fog's values with no fog, "
		  "the alpha reference with no alpha test, the texture factor no stage uses), so a value that moves a frame "
		  "does not make a new record of every draw; and no record is captured while MEM2 has under "
		  "FFXI_GX_ZONE4_FLOOR_KB (1024) unclaimed; 0 the key of every value",
		  LV_RUNTIME,
		  "0 (FFXI_GX_ZONE4_KEY; FFXI_GX_ZONE4_CHURN=1 logs the fields that move)",
		  1, 0, 1, "FFXI_GX_ZONE4_KEY", NULL, lv_z4key_set,
		  lv_z4key_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "z4neg", NULL,
		  "1: a zone draw whose Z4 capture was not kept for its own state (not armed: a stencil, a shader, a "
		  "point light; a texture the capture cannot name; no begin; overflow) is not armed again for 32 frames, until its "
		  "owner's list is released or a switch moves, so the draw does not re-plan its state, log every setter and begin a "
		  "raw capture to be refused; the draw is the old path's as before; 0 every miss armed. 2: also a draw outside the "
		  "zone's body (the effects' element meshes) whose key is new at each miss and whose last two captures were never hit "
		  "is not armed for 32 frames (the churn slots)",
		  LV_RUNTIME,
		  "1 on the Wii with the packet runtime (FFXI_GX_ZONE4_NEG=0 off, 2 the churn slots too), off elsewhere (=1 arms it)",
		  1, 0, 2, "FFXI_GX_ZONE4_NEG", "1", lv_z4neg_set, lv_z4neg_get,
		  0, "", LV_AB_OK, 1.0f, 0 },
		{ "zonecull", NULL,
		  "1: a zone submesh whose Z1 list box (its vertices' positions) is wholly outside one plane of "
		  "the view frustum is not drawn, its state sets left out (it would have drawn no pixel; the PS2's DrawBGModel "
		  "VisibleCheck of each group); 0 every submesh drawn; the [gxworld] line counts the boxes and those outside "
		  "either way",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_ZONECULL=0 off)", 1, 0, 1,
		  "FFXI_GX_ZONECULL", NULL, lv_zonecull_set, lv_zonecull_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "zonegx", NULL,
		  "1: the zone drawn natively into GX end to end (host/zonegx.inc: a segment from the zone's start to its end, "
		  "recipes and light sets kept, one list CALL a submesh; an instance that cannot, or whose plan or recipe MEM2's room "
		  "refuses, lent to port/wii's); 0 port/wii's body and its D3D8 path; decided at the next frame's zone",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_ZONEGX unset or 2; =0 off, =1 a fall ends the frame's)",
		  1, 0, 1, "FFXI_GX_ZONEGX", NULL, lv_zonegx_set, lv_zonegx_get,
		  0, "", LV_AB_OK, 1.0f, 0 },
#endif
		/*  */
		{ "ftolnat", NULL,
		  "1: _ftol (f_1031326c, the CRT's float to int) as native code: one fctiwz below 2^31, the "
		  "exact x87 result (indefinite, 64 bits) otherwise; 0 the translation's; needs the ftol wrap (recomp/meta/wii.json)",
		  LV_RUNTIME, "1 on the Wii (FFXI_FTOL=0 off)", 1, 0, 1,
		  "FFXI_FTOL", NULL, lv_ftolnat_set, lv_ftolnat_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "lookupneg", NULL,
		  "1: rt_lookup_any keeps the targets that are in no image (the imports' thunks), so an "
		  "indirect call to one skips the range checks, the module loop and the longjmp scan; 0 as before",
		  LV_RUNTIME, "1 on the Wii (FFXI_LOOKUP_NEG=0 off)", 1, 0, 1,
		  "FFXI_LOOKUP_NEG", NULL, lv_lookupneg_set, lv_lookupneg_get,
		  0, "", LV_AB_OK, 1.0f, 0 },
		{ "x87cmp", NULL,
		  "1: the x87 compare chains (fcom/fcomp/fucom/ftst, fnstsw ax, test/and/cmp ah or sahf, jcc) are one C "
		  "compare and the jump where nothing reads what the chain leaves (C0-C3, ax, the flags), no helper call and no C0-C3 "
		  "through g; 0 the translation's helpers; a switch of the translation (XI_RECOMP_X87CMP=0 turns it off), so this only reports it",
		  LV_RUNTIME,
		  "1 (XI_RECOMP_X87CMP=0 when the translation is made: 0)", 1,
		  0, 1, NULL, NULL, lv_x87cmp_set, lv_x87cmp_get, 0, "",
		  LV_AB_NO, 0, 0 },
		{ "frcw", NULL,
		  "1: no x87 result goes through the precision control's test and branch (fr_cw): each is as computed, "
		  "and every fldcw, fldenv and frstor stops the program if it loads 24-bit precision (PC=00); 0 the test after "
		  "every result; a switch of the translation (XI_RECOMP_FRCW=0 turns it off), so this only reports it",
		  LV_RUNTIME,
		  "1 (XI_RECOMP_FRCW=0 when the translation is made: 0)", 1, 0,
		  1, NULL, NULL, lv_frcw_set, lv_frcw_get, 0, "", LV_AB_NO, 0,
		  0 },
		{ "rdk", NULL,
		  "1: an x87 load or operation on a word of the image's read-only data that nothing relocates takes it "
		  "as a literal, not through guest memory, every such word checked against the image when it is mapped "
		  "(rt_rdata_check); 0 through guest memory; a switch of the translation (XI_RECOMP_RDATA=0 turns it off), so this only reports it",
		  LV_RUNTIME,
		  "1 (XI_RECOMP_RDATA=0 when the translation is made: 0)", 1, 0,
		  1, NULL, NULL, lv_rdk_set, lv_rdk_get, 0, "", LV_AB_NO, 0,
		  0 },
		{ "ftolsum", NULL,
		  "1: a call of _ftol (f_1031326c) stores and reloads only the registers _ftol reads and changes and "
		  "pops the x87 stack in place, its callers' x87 summaries known; 0 the whole x87 stack read back after it; a switch "
		  "of the translation (XI_RECOMP_FTOL=0 turns it off), so this only reports it",
		  LV_RUNTIME,
		  "1 (XI_RECOMP_FTOL=0 when the translation is made: 0)", 1, 0,
		  1, NULL, NULL, lv_ftolsum_set, lv_ftolsum_get, 0, "",
		  LV_AB_NO, 0, 0 },
#if defined(FFXI_WII)
		/*
		 *
		 */
		{ "gxzone4raw", NULL,
		  "1: a Z4 record's state is a raw GX display list made from the FIFO bytes of its capture draw "
		  "(libogc's own bytes, the draw's matrices, lights, fog and texture factor left out) and a hit calls it in place of "
		  "replaying the record's setters; 0 the setters replayed (level 1); the console's; needs Z4. 2: the hoist: a zone submesh "
		  "draw whose Z4 record is known is drawn before d3d8_host_draw, its record found by the game's own model (a way for each "
		  "submesh, the read set's id: the packet runtime's slice 1; FFXI_GX_ZPKT=0 the old S-key), no packet built (level "
		  "1's replay exactly; 3 both)",
		  LV_RUNTIME,
		  "3 on the Wii (the hoist and the raw lists the packet runtime splits; FFXI_GX_ZONE4RAW=0 off, 1 the raw lists alone, 2 the hoist alone), off elsewhere",
		  1, 0, 3, "FFXI_GX_ZONE4RAW", "1", lv_gxzone4raw_set,
		  lv_gxzone4raw_get, 0, "", LV_AB_OK, 1.0f, 0 },
#endif
		/*
		 *
		 */
		/*  */
		{ "upwriter", NULL,
		  "1: a DrawPrimitiveUP of triangles in the interface's, the names' or the ground shadow's form "
		  "(XYZRHW + DIFFUSE + TEX1, or XYZ + DIFFUSE + TEX1 unlit) has its vertices written as GX's words straight from "
		  "the game's bytes: no copy, no fetch into floats, no vertex structures, no sequence; the state is the draw's "
		  "own and the words the old path's; a draw the form does not fit goes the old way; 0 the old path for all "
		  "([gx] upwriter line: draws, vertices, refused by reason)",
		  LV_RUNTIME, "1 on the Wii (FFXI_GX_UPWRITER=0 off)", 1, 0, 1,
		  NULL, NULL, lv_gx_set, lv_gx_get, 0, "upwriter", LV_AB_OK,
		  1.0f, 0 },
		{ "brightvtx", NULL,
		  "1: a vertex-coloured draw lit past 1 (bright-inexact: colour 0's most times the lights' "
		  "bound past 1, the processor's) drawn by GX's lights at half, a list draw, where every vertex's own Direct3D "
		  "colour (as the processor computes it) is within 1 and its sum within 2: no clamp acts, as for the half's other "
		  "draws; the zone's arrays give begin the vertices (normals and colours, made at the first refusal); not kept "
		  "by Z4; 2 the dry check (the processor's as before, its lit vertices checked: [gx] brightvtx line); 0 the bound "
		  "alone",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_BRIGHTVTX=0 off), 0 elsewhere", 1, 0,
		  1, NULL, NULL, lv_gx_set, lv_gx_get, 0, "brightvtx", LV_AB_OK,
		  1.0f, 0 },
		{ "kmitem", NULL,
		  "1: KmItem::Proc's tail (f_1021dad0: the 81-slot loop over a container's items clearing bit 0 of +0x28 "
		  "and the count of its empty slots) as native code, the game's guest calls around it unchanged; 0 the game's. "
		  "FFXI_KMITEM_DRY=1 runs the tail on a copy and the game's, compares the 18 containers' item bytes and this+6/+8, "
		  "and counts what the PS2's update-count gate would skip ([uifast] line)",
		  LV_RUNTIME, "0 (FFXI_KMITEM)", 1, 0, 1, "FFXI_KMITEM", NULL,
		  lv_kmitem_set, lv_kmitem_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "kmgate", NULL,
		  "1: the PS2's m_UpdateCount gate on KmItem::Proc (Proc__6KmItemFv 0x403b38: the update count "
		  "unchanged, return): f_1021dad0 runs its guest prefix, then returns 1 without the tail when this+0x14 equalled the "
		  "index's +0x198c0 at entry; the calls it lets by take the native tail. 0 every call's tail. FFXI_KMITEM_DRY=1 counts "
		  "the calls it would skip and those that changed something ([uifast] line)",
		  LV_RUNTIME, "0 (FFXI_KMITEM_GATE)", 1, 0, 1,
		  "FFXI_KMITEM_GATE", NULL, lv_kmgate_set, lv_kmgate_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "name2", NULL,
		  "1: the nameplates' second line (f_100d08b0 -> f_10086900) with an empty string does its one effect, the "
		  "world matrix (SetTransform through f_1000bd50), and returns: no projection, no draw (there is none for an empty "
		  "string); 0 the game's. FFXI_NAME2_DRY=1 runs the game's and checks that no draw was reached and the matrix is "
		  "the wrap's ([uifast] line)",
		  LV_RUNTIME, "1 on the Wii (FFXI_NAME2=0 off), 0 elsewhere", 1,
		  0, 1, "FFXI_NAME2", NULL, lv_name2_set, lv_name2_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "envget", NULL,
		  "1: the fog and light getters (f_1018a6f0, f_1018a880, f_1018a3d0, f_1018cec0) as native code, the "
		  "same outputs and st0 bit for bit; 0 the game's. FFXI_ENVGET_DRY=1 runs both on every call and compares ([envfast] "
		  "line)",
		  LV_RUNTIME, "1 on the Wii (FFXI_ENVGET=0 off), 0 elsewhere",
		  1, 0, 1, "FFXI_ENVGET", NULL, lv_envget_set, lv_envget_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "uipkt", NULL,
		  "1: the interface's sprite (f_10120790 and its builds f_1011fe10, f_101203f0), text glyph (f_1011d060) "
		  "and scaled sprite (f_10026ad0) as native writers: the same vertices and device calls, set through d3d8.c's own "
		  "setters, each quad joining the UI batch on an incremental key; 2 so, the key checked against the full compare at "
		  "every native quad; 0 the game's. FFXI_UI_PKT_DRY=1 runs the game's and the native plan from the same state and "
		  "compares ([uifast] uipkt line)",
		  LV_RUNTIME, "0 (FFXI_UI_PKT)", 1, 0, 1, "FFXI_UI_PKT", NULL,
		  lv_uipkt_set, lv_uipkt_get, 0, "", LV_AB_OK, 1.0f, 0 },
#if defined(FFXI_WII)
		{ "nui", NULL,
		  "1: the native writers' quads (uipkt's) straight into GX through the native state owner "
		  "(runtime/portable/gfx/gx_native.h): a recipe a material made once by the device, stage 0's texture through its cache, "
		  "the words as the upwriter's, d3d8.c's state settled once at its next entry; from the next frame. 0 today's way "
		  "([nui] line every 600 frames)",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_NATIVE_UI=0 off), 0 elsewhere", 1, 0,
		  1, NULL, NULL, lv_nui_set, lv_nui_get, 0, "", LV_AB_OK, 1.0f,
		  0 },
#endif
#if defined(HAVE_RESFREE) && defined(HAVE_PS2ENG_FRAME)
		{ "resfree", NULL,
		  "1: a root resource whose count reaches 0 (the exit of SubRef f_10071ec0) is queued and, at the "
		  "next frame's hook, destroyed by the game's own f_10073b20 if still valid, a root, at 0 with bit 15 clear, not "
		  "locked and ref-0 for FFXI_PS2_RESFREE_MS (the PS2's SubRef frees at 0; the PC keeps it until a load runs short "
		  "or a zone change); 0 the PC's way. The [heap] line counts the frees and the skips",
		  LV_RUNTIME, "0 (FFXI_PS2_RESFREE)", 1, 0, 1,
		  "FFXI_PS2_RESFREE", NULL, lv_resfree_set, lv_resfree_get, 0,
		  "", LV_AB_OK, 5.0f, 12.0f },
#else
		{ "resfree", NULL,
		  "1: a resource freed at its last release (host/resfree.inc not in this build: FFXI_PS2_RESFREE at "
		  "boot)",
		  LV_BOOT, "unset", 1, 0, 1, "FFXI_PS2_RESFREE", NULL, NULL,
		  NULL, 0, "", LV_AB_OK, 0, 0 },
#endif
#if defined(FFXI_WII)
		/*
		 *
		 */
		{ "charslist", NULL,
		  "1: each stage B group's state (its texture, shader and the actor's render states, but not its "
		  "lights' values, ambient, texture factor or fog) is kept as a record under its mesh segment and counted: records "
		  "found, distinct records in a window, variants a segment holds, light sets that repeat, groups a list could not "
		  "serve ([charslist] line); the groups are drawn as before (the raw state lists are not built); 0 not counted",
		  LV_RUNTIME, "0 (FFXI_GX_CHARSLIST=1 arms it at boot)", 1, 0,
		  1, "FFXI_GX_CHARSLIST", "1", lv_charslist_set,
		  lv_charslist_get, 0, "", LV_AB_OK, 1.0f, 0 },
#endif
		/*
		 *
		 */
		/*  */
		/*  */
		{ "shadowz1", NULL,
		  "1: an actor's ground shadow (f_101865b0, the PC's KO_ShadowMapping) as one external draw of the "
		  "device: the native walk's own vertices (as the UP writer words them) kept, each mesh's world and culling set within "
		  "the draw, one begin (exact: every GX draw as the game's, [gxshadowz1] line); 0 a draw a mesh (shadowrx's, or the "
		  "game's); with shadowbox 2 the footprint cull where exact ([gxshadow] footprint line)",
		  LV_RUNTIME,
		  "1 on the Wii (FFXI_GX_SHADOWZ1=0 off), 0 elsewhere", 1, 0, 1,
		  "FFXI_GX_SHADOWZ1", "1", lv_shadowz1_set, lv_shadowz1_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "g1count", NULL,
		  "1: a counter only, nothing else changes: where a character mesh's stream is compiled, what character "
		  "skinning on GX's matrix palette would need (the share of weighted vertices with |Ra pA - Rb pB| under eps, the unique "
		  "(a, b, w) a segment and a 10-slot packet, the display list bytes; [g1count] lines); 2 the second level ("
		  "the normals as vectors, the gap's distribution, the slots over both halves, the lists as the allocator would build them, "
		  "the bind columns, eligibility at each draw; [g1count2] lines)",
		  LV_BOOT, "0 (FFXI_GX_G1COUNT at boot)", 1, 0, 2,
		  "FFXI_GX_G1COUNT", NULL, NULL, NULL, 0, "", LV_AB_OK, 0, 0 },
		{ "palskindry", NULL,
		  "N: the palette skin's core run beside today's skin, drawing nothing: for one mesh draw in N the "
		  "mesh's palette data is built (bind columns, slot table, each segment's display list), the actor's blocks composed with the "
		  "device's matrices, the lists decoded as GX reads them and compared with today's skin times the same matrices (the bound of "
		  "design 4.5, the triangle stream, the mirror seams, the slots' recipes; [palskin] dry lines); 0 off",
		  LV_BOOT, "0 (FFXI_GX_PALSKIN_DRY at boot)", 1, 0, 1000000,
		  "FFXI_GX_PALSKIN_DRY", NULL, NULL, NULL, 0, "", LV_AB_OK, 0,
		  0 },
		{ "palskin", NULL,
		  "1: a stage B mesh's vertices are not skinned by the processor: its group packets carry the mesh's "
		  "static bind-space columns, each segment half drawn by a display list whose vertices each choose one of GX's ten "
		  "matrices (PNMTXIDX) and whose own indexed loads take the slots they need from the half's palette block (the actor's "
		  "rigid bones and envelopes w Ma Ra^-1 + (1 - w) Mb Rb^-1, composed with the draw's own position and normal matrices); "
		  "the mirrored half the same list, its own block; a mesh the palette does not take (env or reflection materials, a "
		  "point light, a followed fade, an order that shows, another skeleton, the rest gap, the cap or build budget) skinned "
		  "as before ([palskin] line); 0 the processor's skin",
		  LV_RUNTIME,
		  "1 on the Wii with stage B (FFXI_GX_PALSKIN=0 the processor's skin), 0 elsewhere (=1 arms it)",
		  1, 0, 1, "FFXI_GX_PALSKIN", "1", lv_palskin_set,
		  lv_palskin_get, 0, "", LV_AB_OK, 1.0f, 0 },
#if defined(FFXI_WII)
		/*
		 *
		 */
		/*  */
		/*
		 * (the palette groups on the runtime too; the [cpkt] palette
		 * line)
		 */
		{ "zpkt", NULL,
		  "2: a zone submesh draw whose way found its record (the hoist, gxzone4raw 2 or 3) drawn by the packet runtime "
		  "in segments of such draws: the record's program and map lists called where it is not the record GX holds, the "
		  "instance's matrices once an instance, the light set, fog and texture factor where they moved, every load the direct "
		  "layer's own setter (exact: the dry check compares the register file the segment leaves with begin's); 1 slice 1's run "
		  "of the same records",
		  LV_RUNTIME,
		  "2 on the Wii with gxzone4raw 3 (FFXI_GX_ZPKT=1 slice 1's run, 0 the old S-key), off elsewhere (=2 arms it)",
		  1, 1, 2, "FFXI_GX_ZPKT", "2", lv_zpkt_set, lv_zpkt_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "zpktx", NULL,
		  "the packet runtime's slice 3, a bit each (zpkt 2): 1 the lamps kept (a point light's choice made at the run "
		  "from the instance's world and the entry's box, brightvtx's half by the vertices likewise), 2 a stage read with none bound "
		  "kept, 4 the processor-lit draws' lit colours kept, 8 the light sets made at the run (a turning camera's), 16 the body's "
		  "setters deferred; 0 slice 2's",
		  LV_RUNTIME,
		  "11 on the Wii (1, 2 and 8; FFXI_GX_ZPKTX=bits at boot, 0 slice 2's alone), 0 elsewhere",
		  1, 0, 31, "FFXI_GX_ZPKT", "2", lv_zpktx_set, lv_zpktx_get, 0,
		  "", LV_AB_OK, 1.0f, 0 },
		{ "zpktfast", NULL,
		  "the zone's runtime hit made straight (zpkt 2), each item exact: 1 every item; else 2 the lamps (the passes "
		  "numbered by their content, an instance's light set found by the sets' index and made in one light step), 4 the lights' copy "
		  "left in the hoist's packet where it holds it, 8 the records' heads by their number, 16 the values held by their words, 32 the "
		  "scene's step once a hit, 64 the front's gates held for the segment; 0 as before",
		  LV_RUNTIME,
		  "1 on the Wii (every item; FFXI_GX_ZPKT_FAST=0 off, any odd value every item, else the bits), 0 elsewhere",
		  1, 0, 1, "FFXI_GX_ZPKT", "2", lv_zpktfast_set,
		  lv_zpktfast_get, 0, "", LV_AB_OK, 1.0f, 0 },
		{ "cpkt", NULL,
		  "1: a stage B character group whose way (the mesh segment's: V, the characters' read set's id, the textures, the "
		  "light set's half) names its record drawn by the packet runtime in segments: its lists where GX holds another record's, the "
		  "instance's matrices, the light set, fog and texture factor where they moved, each half's arrays and the segment's list "
		  "(exact: the dry check compares the register file with the whole path's); 0 the whole path",
		  LV_RUNTIME,
		  "1 on the Wii (armed and on; FFXI_GX_CPKT=0 not armed, the whole path), 0 elsewhere (=1 arms it)",
		  1, 0, 1, "FFXI_GX_CPKT", "1", lv_cpkt_set, lv_cpkt_get, 0, "",
		  LV_AB_OK, 1.0f, 0 },
		{ "cpktpal", NULL,
		  "1 (with cpkt 1): a palette group (the mesh's bind columns, each half's block, the segment's palette "
		  "list) on the packet runtime too, its record a palette draw's (exact: the dry check's register files, the blocks' matrices "
		  "compared with the whole path's begin's); 0 the palette groups the whole path's",
		  LV_RUNTIME,
		  "1 with cpkt armed (the Wii's default; FFXI_GX_CPKT_PAL=0 sets 0 at boot)",
		  1, 0, 1, "FFXI_GX_CPKT", "1", lv_cpktpal_set, lv_cpktpal_get,
		  0, "", LV_AB_OK, 1.0f, 0 },
#endif
	};
	for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); ++i)
		lv_add(r, &fixed[i]);
}

static void lv_list(void)
{
	fprintf(stderr,
		"[lever] %d levers (FFXI_LEVERS=name=value,...; FFXI_LEVER_AB=arm,arm;period=8;settle=10; patterns "
		"cfg<id>, gx.<switch>, env.<NAME>):\n",
		g_lv.n);
	for (int i = 0; i < g_lv.n; ++i) {
		const struct Lever *l = &g_lv.l[i];
		char on[24] = "-", off[24] = "the A/B's start";
		if (l->on == l->on)
			snprintf(on, sizeof(on), "%g", l->on);
		if (l->has_off)
			snprintf(off, sizeof(off), "%g", l->off);
		char ab[64] = "";
		if (l->kind == LV_RUNTIME && l->ab == LV_AB_NO)
			snprintf(ab, sizeof(ab), "; set once, no A/B");
		else if (l->kind == LV_RUNTIME && l->period_s > 0)
			snprintf(ab, sizeof(ab),
				 "; an A/B settles %g s, windows %g s",
				 l->settle_s, l->period_s);
		else if (l->kind == LV_RUNTIME && l->settle_s > 0)
			snprintf(ab, sizeof(ab), "; an A/B settles %g s",
				 l->settle_s);
		fprintf(stderr,
			"[lever]   %-12s%s%-4s %-7s default %s; PS2 %s, off %s%s%s%s: %s\n",
			l->name, l->alias ? " " : "", l->alias ? l->alias : "",
			l->kind == LV_BOOT ? "boot" : "runtime",
			l->def ? l->def : "-", on, off, l->env ? "; " : "",
			l->env ? l->env : "", ab, l->desc);
	}
}

/* ---- the start ---- */
static void lv_arm(const struct Lever *l)
{
	if (l->kind == LV_RUNTIME && l->env && l->arm && !getenv(l->env)) {
		lv_setenv(l->env, l->arm);
		fprintf(stderr,
			"[lever] %s: %s=%s at the start (it arms the lever)\n",
			l->name, l->env, l->arm);
	}
}

static void levers_boot(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	lv_registry();
	{
		/* The dry check runs with no lever named. */
		const char *dry = getenv("FFXI_LIGHTCACHE_DRY");
		char why[8];
		if (dry && *dry == '1')
			lv_lightcache_set(NULL, 1, why, sizeof(why)),
				fprintf(stderr,
					"[lever] lightcache: the dry check (FFXI_LIGHTCACHE_DRY=1)\n");
#if defined(FFXI_WII)
		/* On by default on the Wii; FFXI_LIGHTCACHE=0 turns it off. */
		else {
			const char *lc = getenv("FFXI_LIGHTCACHE");
			if (!(lc && *lc == '0'))
				lv_lightcache_set(NULL, 1, why, sizeof(why));
		}
#endif
#if defined(FFXI_WII) && defined(HAVE_LV_NEAR)
		{
			/*
			 * nearest first by default on the Wii, so the cap of 15
			 * keeps the nearest (the PS2's PutDisplayList order);
			 * FFXI_NEARFIRST=0 or the lever off
			 */
			const char *nf = getenv("FFXI_NEARFIRST");
			if (!(nf && *nf == '0'))
				lv_near_set(NULL, 1, why, sizeof(why));
		}
#endif
	}
#if defined(FFXI_WII)
	{
		char line[128];
		lv_layout_line(lv_layout_tag(), line, sizeof(line));
		fputs(line, stderr);
	}
#endif
	const char *list = getenv("FFXI_LEVERS");
	if (list && !strcmp(list, "list"))
		lv_list(), list = NULL;
#if defined(FFXI_WII)
	/*
	 * Wii defaults set as boot levers, each unless FFXI_LEVERS names it or
	 * its own switch is 0
	 */
	static char lv_deflist[512];
	{
		static const struct {
			const char *lever;
			const char *off;
		} defs[] = {
			{ "skinps", "FFXI_GX_SKINPS" },
			{ "lampsgx", "FFXI_GX_LAMPSGX" },
			{ "zonecull", "FFXI_GX_ZONECULL" },
			{ "ftolnat", "FFXI_FTOL" },
			{ "lookupneg", "FFXI_LOOKUP_NEG" },
			{ "upwriter", "FFXI_GX_UPWRITER" },
			{ "brightvtx", "FFXI_GX_BRIGHTVTX" },
		};
		size_t at = (size_t)snprintf(lv_deflist, sizeof(lv_deflist),
					     "%s", list && *list ? list : "");
		for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]) &&
				   at < sizeof(lv_deflist);
		     ++i) {
			const char *sw = getenv(defs[i].off);
			if ((sw && *sw == '0') ||
			    (list && strstr(list, defs[i].lever)))
				continue;
			at += (size_t)snprintf(lv_deflist + at,
					       sizeof(lv_deflist) - at,
					       "%s%s=1", at ? "," : "",
					       defs[i].lever);
		}
		list = lv_deflist[0] ? lv_deflist : list;
	}
#endif
	struct LvSetting set[48];
	char err[160];
	int n = list && *list ?
			lv_parse_settings(list, set, 48, err, sizeof(err)) :
			0;
	if (n < 0)
		fprintf(stderr, "[lever] FFXI_LEVERS: %s: none set\n", err),
			n = 0;
	for (int i = 0; i < n; ++i) {
		struct Lever *l = lv_find(&g_lv, set[i].name);
		double v = 1.0;
		if (!l) {
			fprintf(stderr,
				"[lever] FFXI_LEVERS: no lever %s (FFXI_LEVERS=list names them)\n",
				set[i].name);
			continue;
		}
		if (l->kind == LV_BOOT) {
			const char *val = set[i].val[0] ? set[i].val : "1";
			if (getenv(l->env))
				fprintf(stderr,
					"[lever] %s: %s is set already (%s): kept\n",
					l->name, l->env, getenv(l->env));
			else
				lv_setenv(l->env, val),
					fprintf(stderr, "[lever] %s: %s=%s\n",
						l->name, l->env, val);
			continue;
		}
		if (set[i].val[0] && !lv_value(set[i].val, &v)) {
			fprintf(stderr,
				"[lever] FFXI_LEVERS: %s=%s: not a number\n",
				set[i].name, set[i].val);
			continue;
		}
		if (l->arm && v != 0)
			lv_arm(l);
		g_lv_want[lv_idx(l)] = v,
		g_lv_wanted[lv_idx(l)] =
			1; /* (set at the first frame it can be) */
		fprintf(stderr,
			"[lever] %s = %g from the first frame it can be set\n",
			l->name, v);
	}
	const char *ab = getenv("FFXI_LEVER_AB");
	if (ab && *ab) {
		struct LvAbSpec spec;
		int ok = lv_ab_parse(ab, &spec, err, sizeof(err)) == 0;
		if (!ok)
			fprintf(stderr, "[lever] FFXI_LEVER_AB: %s: no A/B\n",
				err);
		for (int a = 0; ok && a < spec.narms; ++a)
			for (int m = 0; ok && m < spec.arm[a].n; ++m) {
				struct LvMember *mb = &spec.arm[a].m[m];
				struct Lever *l = lv_find(&g_lv, mb->name);
				if (!l || l->kind != LV_RUNTIME || !l->set ||
				    l->ab == LV_AB_NO) {
					fprintf(stderr,
						"[lever] FFXI_LEVER_AB: %s %s: no A/B\n",
						mb->name,
						!l ? "is no lever (FFXI_LEVERS=list)" :
						l->kind != LV_RUNTIME ?
						     "is set only at the start (FFXI_LEVERS)" :
						!l->set ?
						     "is not in this build" :
						     "acts on an event (a reload, every cache made again): set it once "
						     "(FFXI_LEVERS) and compare boots");
					ok = 0;
					break;
				}
				/*
				 * (the A/B's settle and period: the longest its
				 * levers need)
				 */
				if (l->settle_s > spec.settle_s)
					spec.settle_s = l->settle_s;
				if (l->period_s > spec.period_s)
					spec.period_s = l->period_s;
				if (!mb->has_on) {
					if (l->on != l->on) {
						fprintf(stderr,
							"[lever] FFXI_LEVER_AB: %s has no PS2 value: give one (%s=<on> or <off>:<on>)\n",
							mb->name, mb->name);
						ok = 0;
						break;
					}
					mb->on = l->on, mb->has_on = 1;
				}
				if (!mb->has_off && l->has_off)
					mb->off = l->off, mb->has_off = 1;
				lv_arm(l);
			}
		if (ok && spec.period_s < spec.settle_s + 3.0)
			spec.period_s = spec.settle_s +
					3.0; /* (at least 3 s measured) */
		if (ok) {
			lv_ab_init(&g_lv_ab, &spec);
			g_lv_ab_on = 1;
			static const char *const ORDER[] = {
				"the baseline between every two arms, the arms shuffled",
				"shuffled", "in turn"
			};
			fprintf(stderr,
				"[lever] ab: %d arms, %d states, a window %.1f s with %.1f s settling (and %d frames at least; at "
				"least %d measured), order %s (seed %u), %s; from %.0f s after the first zone-in, %.0f s after any other\n",
				spec.narms, lv_states(&spec), spec.period_s,
				spec.settle_s, spec.settle_frames,
				spec.minframes, ORDER[spec.order], spec.seed,
				spec.cycles ? "cycles given" :
					      "until the run ends",
				spec.delay_s, spec.hold_s);
		}
	}
}

/* ---- each frame ---- */
/*
 * state's levers set. A lever already at its value is left alone (no gx step
 * queued, no Config set again), unless all: the A/B's start, and the same state
 * again after a zone-in's hold (the game may have put its own value back). A
 * lever not set yet (LV_LATER) is tried each frame of the settle: the window is
 * flagged only if it is still not set when the measure begins; one refused
 * flags it at once.
 */
static void lv_ab_set_state(int state, int all)
{
	struct LvAb *ab = &g_lv_ab;
	char line[512], label[80];
	lv_state_label(&ab->spec, state, label, sizeof(label));
	int o = snprintf(line, sizeof(line),
			 "[lever] set state %s (window %d):", label,
			 ab->windows + 1);
	g_lv_ab_late = 0;
	for (int a = 0; a < ab->spec.narms; ++a)
		for (int m = 0; m < ab->spec.arm[a].n; ++m) {
			const struct LvMember *mb = &ab->spec.arm[a].m[m];
			struct Lever *l = lv_find(&g_lv, mb->name);
			double v = lv_state_arm_on(&ab->spec, state, a) ?
					   mb->on :
					   mb->off,
			       now;
			if (l && !all && !g_lv_wanted[lv_idx(l)] &&
			    lv_get(l, &now) && now == v)
				continue;
			int r = l ? lv_set_now(l, v, NULL) : LV_NEVER;
			if (r == LV_NEVER)
				ab->win.flags |= LV_F_SETERR;
			g_lv_ab_late += r == LV_LATER;
			if (o < (int)sizeof(line))
				o += snprintf(line + o,
					      sizeof(line) - (size_t)o,
					      " %s=%g%s", mb->name, v,
					      r == LV_OK    ? "" :
					      r == LV_LATER ? "(later)" :
							      "(refused)");
		}
	fprintf(stderr, "%s\n", line);
}

/* an A/B lever still to set (LV_LATER) */
static int lv_ab_unset(void)
{
	struct LvAb *ab = &g_lv_ab;
	for (int a = 0; a < ab->spec.narms; ++a)
		for (int m = 0; m < ab->spec.arm[a].n; ++m) {
			struct Lever *l =
				lv_find(&g_lv, ab->spec.arm[a].m[m].name);
			if (l && g_lv_wanted[lv_idx(l)])
				return 1;
		}
	return 0;
}

/*
 * the A/B begins: each lever's value now, the off of those without a fixed one
 * and what is put back at the end
 */
static void lv_ab_start(void)
{
	struct LvAb *ab = &g_lv_ab;
	for (int a = 0; a < ab->spec.narms; ++a)
		for (int m = 0; m < ab->spec.arm[a].n; ++m) {
			struct LvMember *mb = &ab->spec.arm[a].m[m];
			struct Lever *l = lv_find(&g_lv, mb->name);
			double v;
			int known = l && lv_get(l, &v);
			g_lv_restore[a][m] = known ? v : mb->off,
			g_lv_restore_known[a][m] = known || mb->has_off;
			/*
			 * (a Config the PS2 profile did not hold: handed back
			 * to the character at the end, not held at its value)
			 */
			if (l && l->set == lv_cfg_set &&
			    xi_config_want(l->id) < 0)
				g_lv_restore[a][m] = -1,
				g_lv_restore_known[a][m] = 1;
			if (!mb->has_off) {
				mb->off = known ? v : 0.0, mb->has_off = 1;
				if (!known)
					fprintf(stderr,
						"[lever] ab: %s's value not known yet: off is 0 (give %s=<off>:<on>)\n",
						mb->name, mb->name);
			}
			fprintf(stderr,
				"[lever] ab: arm %s: %s off %g, on %g\n",
				ab->spec.arm[a].label, mb->name, mb->off,
				mb->on);
		}
}

static void lv_ab_done(void)
{
	struct LvAb *ab = &g_lv_ab;
	for (int a = 0; a < ab->spec.narms; ++a)
		for (int m = 0; m < ab->spec.arm[a].n; ++m) {
			struct Lever *l =
				lv_find(&g_lv, ab->spec.arm[a].m[m].name);
			if (l && g_lv_restore_known[a][m])
				lv_set_now(l, g_lv_restore[a][m], NULL);
		}
	fprintf(stderr,
		"[lever] ab: done after %d cycles, %d windows; the levers put back\n",
		ab->cycle, ab->windows);
}

static void levers_frame(void)
{
	static uint64_t last_ns, zone_when;
	static uint64_t draws0, verts0;
	static int zone = -1;
	uint64_t now_ns = rt_monotonic_ns();
	double frame_ms = last_ns ? (double)(now_ns - last_ns) / 1e6 : 0.0;
	last_ns = now_ns;
	/*
	 * the values still to set (FFXI_LEVERS', and an A/B's that could not be
	 * set at once): a few frames apart, each frame while an A/B's state
	 * settles
	 */
	static unsigned int tick;
	int settling = g_lv_ab_on && g_lv_ab_late &&
		       g_lv_ab.phase == LV_PH_SETTLE;
	if (++tick % 8 == 1 || settling)
		for (int i = 0; i < g_lv.n; ++i)
			if (g_lv_wanted[i])
				lv_set_now(&g_lv.l[i], g_lv_want[i], "set");
	if (!g_lv_ab_on)
		return;
	struct LvSample s;
	memset(&s, 0, sizeof(s));
	s.frame_ms = frame_ms;
	uint64_t d = 0, v = 0;
	d3d8_draw_counts(&d, &v);
	s.draws = (uint32_t)(d - draws0), s.verts = (uint32_t)(v - verts0);
	draws0 = d, verts0 = v;
#if defined(FFXI_CHARS_DRAWN)
	/*
	 * (XiActor::SysDraw zeroes it, OnDraw counts: this frame's characters)
	 */
	s.chars = rd32(FFXI_CHARS_DRAWN + RD);
#endif
	s.actors = -1;
#if defined(FFXI_ACTOR_LIST)
	{
		/*
		 * (the actors in the game's list, drawn or not: the scene,
		 * which no lever moves; tools/lever_ab.py matches baselines on
		 * it)
		 */
		int n = 0;
		for (uint32_t a = rd32(FFXI_ACTOR_LIST + RD); a && n < 1024;
		     a = rd32(a + 0x54u))
			++n;
		s.actors = n < 1024 ? n : -1;
	}
#endif
	s.buffers = -1;
#if defined(FFXI_DISPBUFF)
	{
		/*
		 * (the buffers in DISPBUFF's 1,024 lists, linked by +0xe8:
		 * XiAtelBuff::Idle puts every buffer there, and dispobj's cap
		 * of drawn objects deletes objects, not buffers, so this stays
		 * where the actors in the list fall from 41 to about 16;
		 * tools/lever_ab.py keys its scenes on it. A frame's walk:
		 * 1,024 heads and the chains, 5 us)
		 */
		int n = 0;
		for (uint32_t h = 0; h < 1024 && n < 4096; ++h)
			for (uint32_t b = rd32(FFXI_DISPBUFF + RD + 4u * h),
				      k = 0;
			     b && k < 4096 && n < 4096;
			     b = rd32(b + 0xe8u), ++k)
				++n;
		s.buffers = n < 4096 ? n : -1;
	}
#endif
	uint8_t b[0x34];
	uint64_t when = 0;
	s.zone = zone;
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) >= 0x32) {
		zone = s.zone = b[0x30] | b[0x31] << 8;
		if (when != zone_when)
			s.zoned = 1, zone_when = when;
	}
	s.faults_ms = -1.0;
#if defined(FFXI_WII)
	struct XiMmuPressure p;
	if (xi_mmu_pressure(&p))
		s.faults_ms = p.data_ms;
#endif
	if (!frame_ms)
		return;
	int ev = lv_ab_frame(&g_lv_ab, now_ns / 1000000ull, &s);
	if (ev & LV_EV_WINDOW) {
		char line[400];
		lv_win_line(&g_lv_ab.spec, &g_lv_ab.done_win, line,
			    sizeof(line));
		fprintf(stderr, "%s\n", line);
#if defined(FFXI_WII)
		gfx_gx_zone3_window(1, g_lv_ab.done_win
					       /*
				 * (zone_draw's figures in the window: [gxzone3]
				 * window N)
				 */
					       .n);
		gfx_gx_zone4_window(
			1, g_lv_ab.done_win.n); /* ([gxzone4] window N) */
		gfx_gx_zone4raw_window(
			1, g_lv_ab.done_win.n); /* ([gxzone4raw] window N) */
#endif
#if defined(HAVE_LV_NEAR)
		if (g_lv_near_frames)
			fprintf(stderr,
				"[lever] nearfirst: %u of %u frames sorted, at most %u actors\n",
				g_lv_near_sorts, g_lv_near_frames,
				g_lv_near_most);
		g_lv_near_sorts = g_lv_near_frames = g_lv_near_most = 0;
#endif
	}
	if (ev & LV_EV_START)
		lv_ab_start();
	if (ev & LV_EV_SET)
		lv_ab_set_state(g_lv_ab.state,
				(ev & LV_EV_START) ||
					g_lv_ab.win.prev == g_lv_ab.state);
	if (ev & LV_EV_MEASURE) {
		if (g_lv_ab_late && lv_ab_unset())
			g_lv_ab.win.flags |= LV_F_SETERR;
		g_lv_ab_late = 0;
		fprintf(stderr, "[lever] measure %d\n", g_lv_ab.win.n);
#if defined(FFXI_WII)
		gfx_gx_zone3_window(0, g_lv_ab.win.n);
		gfx_gx_zone4_window(0, g_lv_ab.win.n);
		gfx_gx_zone4raw_window(0, g_lv_ab.win.n);
#endif
	}
	if (ev & LV_EV_DONE)
		lv_ab_done(), g_lv_ab_on = 0;
	/*
	 * (the time spent here logging and setting, not the game's: kept out of
	 * the next frame's)
	 */
	if (ev)
		last_ns = rt_monotonic_ns();
}

/*
 * the start (host64.c's main; on the Wii main_wii.c's first, once its arguments
 * are in the environment)
 */
void xi_levers_boot(void)
{
	levers_boot();
}
