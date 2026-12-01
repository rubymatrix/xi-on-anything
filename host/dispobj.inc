/*
 * dispobj: the PS2's object cap, on the game's own variable. Included by
 * host64.c (through ps2limits.inc) after chars_cap and the PS2 engine's
 * behaviours, before the levers. It reads chars_cap's g_cap.
 *
 * The PS2's PutDisplayList makes an actor object for the nearest DISPOBJMAX
 * buffers of DISPBUFF and deletes every other one's object. SysMove and
 * SysDraw walk the objects only, so a buffer past the cap gets no OnMove,
 * no OnDraw and no name. This client has the same function
 * (f_10095900), with its cap from f_10095d80: a variable that holds 50 and
 * that nothing writes, or 130 while ZoneSetUp's byte is set for some zones.
 * Without this, the Wii's cap of 15 lands only on Config 60's counter in
 * OnDraw (chars_cap), which skips KzObject::Draw and nothing else.
 *
 * Switches:
 *   FFXI_DISPOBJ=1       the cap is chars_cap's current value when its hook
 *                        is on, else FFXI_DISPOBJ_MAX (15). On by default
 *                        on the Wii. The lever "dispobj".
 *   FFXI_DISPOBJ_COUNT=1 a [dispobj] line every 5 s: buffers, objects,
 *                        where their actors end up, and how many of the 15
 *                        nearest reach OnDraw's counter. No change in
 *                        behaviour. Off by default.
 *   FFXI_DISPOBJCAM=1    the bucket origin is the camera's eye (the PS2's
 *                        CameraPos), not the player's actor. Off by
 *                        default. The lever "dispobjcam".
 */
#if defined(FFXI_WRAP_DISPOBJ_CAP) && defined(FFXI_WRAP_DISPOBJ_PUT) &&     \
	defined(FFXI_WRAP_DISPOBJ_NEW) && defined(FFXI_WRAP_DISPOBJ_DEL) && \
	defined(FFXI_WRAP_DISPOBJ_ONDRAW) &&                                \
	defined(FFXI_WRAP_DISPOBJ_ORIGIN) && defined(FFXI_ACTOR_LIST) &&    \
	defined(FFXI_CHARS_DRAWN) && defined(FFXI_POSE_CAMERA) &&           \
	defined(FFXI_DISPBUFF) && defined(FFXI_DISPOBJ_COUNT) &&            \
	defined(FFXI_DISPOBJ_ZONE130) && defined(FFXI_DISPOBJ_ORG_X) &&     \
	defined(FFXI_DISPOBJ_ORG_Z) && defined(FFXI_DISPOBJ_CAP_CFG)
#define HAVE_DISPOBJ 1
#include "dispobj.h"
extern GuestFn rt_wrap_dispobj_cap, rt_wrap_dispobj_put, rt_wrap_dispobj_new,
	rt_wrap_dispobj_del, rt_wrap_dispobj_ondraw, rt_wrap_dispobj_origin;
extern const GuestFn rt_orig_dispobj_cap, rt_orig_dispobj_put,
	rt_orig_dispobj_new, rt_orig_dispobj_del, rt_orig_dispobj_ondraw,
	rt_orig_dispobj_origin;

enum {
	/* 1,024 list heads, one per bucket. Buffers link by +0xe8. */
	DO_DISPBUFF = FFXI_DISPBUFF,
	DO_BUCKETS = 1024,
	/* The objects PutDisplayList made this frame. */
	DO_COUNT = FFXI_DISPOBJ_COUNT,
	/* While set, the cap is 130. */
	DO_ZONE130 = FFXI_DISPOBJ_ZONE130,
	/* The bucket origin the origin function writes. */
	DO_ORG_X = FFXI_DISPOBJ_ORG_X,
	DO_ORG_Z = FFXI_DISPOBJ_ORG_Z,
	DO_NEAREST = 15, /* the cap the ranks are read for */
	DO_MAXREC = 512,
	DO_MAXBUF = 4096,
};

/* What an object's OnDraw did this frame. */
enum {
	DO_S_NONE =
		0, /* no OnDraw: behind the camera, clipped, or no skeleton */
	DO_S_HIDDEN, /* its hidden path: Config 60's counter not touched */
	DO_S_OVER, /* the counter touched, over the cap: no KzObject::Draw */
	DO_S_DRAWN, /* the counter touched, under the cap */
	DO_S_N
};

static int g_do_count, g_do_on, g_do_cam;
static int g_do_max = 15;
static int g_do_max_set; /* FFXI_DISPOBJ_MAX given: it, not chars_cap's value */

struct DoRec {
	uint32_t actor;
	uint8_t s;
};
static struct DoRec g_do_rec[DO_MAXREC];
static int g_do_nrec, g_do_in_put;

struct DoAcc {
	uint32_t frames, buffers, objects, listed, after, max_objects;
	uint32_t cls[DO_S_N]; /* the objects' states, summed over frames */
	uint32_t org_n, org_s[DO_S_N]; /* the 15 nearest by the bucket origin */
	uint32_t cam_n, cam_s[DO_S_N]; /* the 15 nearest by the camera's eye */
	uint32_t same; /* in both sets of 15 */
	/* made: ObjectNew found ResFlag clear; put: inside PutDisplayList */
	uint32_t new_all, new_made, new_put, del_all, del_put;
	double org_cam_d2; /* origin to eye, squared, summed */
	uint32_t org_cam_n;
	uint32_t org_is_player, org_known;
	/* buffers by type (+0xee), and those that reach the counter */
	uint32_t typ[8], typ_hit[8];
	/* the player's and target's actors: found, or without an object */
	uint32_t pl_have, pl_miss, tg_have, tg_miss;
};
static struct DoAcc g_do_acc;
/* The last sample's origin, camera eye and player, as (x, z). */
static float g_do_last[3][2];
static int g_do_last_player;

static int do_cap_now(void)
{
#if defined(HAVE_CHARS_CAP)
	return dispobj_cap_value(g_do_max, g_do_max_set, g_cap_mode, g_cap);
#else
	return dispobj_cap_value(g_do_max, g_do_max_set, 0, -1);
#endif
}

/* The cap: 130 where ZoneSetUp says so, else the PS2's DISPOBJMAX as ours. */
static void do_w_cap(Guest *g)
{
	if (rd8(DO_ZONE130 + RD)) {
		rt_orig_dispobj_cap(g);
		return;
	}
	rt_return(g, (uint32_t)do_cap_now(), 0);
}

/* The game writes the player's place as the origin; the eye replaces it. */
static void do_w_origin(Guest *g)
{
	uint32_t scene, cam;

	rt_orig_dispobj_origin(g);
	scene = rd32(FFXI_POSE_CAMERA + RD);
	cam = scene ? rd32(scene + 0x50u) : 0;
	if (cam) {
		wr32(DO_ORG_X + RD, rd32(cam + 0x44u));
		wr32(DO_ORG_Z + RD, rd32(cam + 0x4cu));
	}
}

/* XiSkeletonActor::OnDraw, this in ecx: what the counter did. */
static void do_w_ondraw(Guest *g)
{
	uint32_t actor = g->ecx, before = rd32(FFXI_CHARS_DRAWN + RD);
	rt_orig_dispobj_ondraw(g);
	uint32_t after = rd32(FFXI_CHARS_DRAWN + RD);
	int s = dispobj_ondraw_state(before, after,
				     rd32(FFXI_CHARS_DRAWN + 4u + RD));
	for (int i = 0; i < g_do_nrec; ++i)
		if (g_do_rec[i].actor == actor) {
			if (s > g_do_rec[i].s)
				g_do_rec[i].s = (uint8_t)s;
			return;
		}
	if (g_do_nrec < DO_MAXREC) {
		g_do_rec[g_do_nrec].actor = actor;
		g_do_rec[g_do_nrec].s = (uint8_t)s;
		++g_do_nrec;
	}
}

static int do_state(uint32_t actor)
{
	for (int i = 0; i < g_do_nrec; ++i)
		if (g_do_rec[i].actor == actor)
			return g_do_rec[i].s;
	return DO_S_NONE;
}

static void do_w_new(Guest *g)
{
	/*
	 * The game calls it for every buffer every frame. It returns at once
	 * while ResFlag (+0x120 bit 9) is set, so only a call that finds the
	 * flag clear makes an actor.
	 */
	++g_do_acc.new_all;
	if (!(rd32(g->ecx + 0x120u) & 0x200u)) {
		++g_do_acc.new_made;
		g_do_acc.new_put += g_do_in_put;
	}
	rt_orig_dispobj_new(g);
}

static void do_w_del(Guest *g)
{
	++g_do_acc.del_all;
	g_do_acc.del_put += g_do_in_put;
	rt_orig_dispobj_del(g);
}

/* Sampled before PutDisplayList: the buffers as SysDraw left them. */
static void do_sample(void)
{
	static uint32_t obj[DO_MAXBUF], bufp[DO_MAXBUF];
	static float cd2[DO_MAXBUF];
	int n = 0;
	uint32_t buffers = 0;
	for (int b = 0; b < DO_BUCKETS; ++b) {
		int guard = 0;
		for (uint32_t p = rd32(DO_DISPBUFF + 4u * (uint32_t)b + RD);
		     p && guard < 2048; p = rd32(p + 0xe8u), ++guard) {
			++buffers;
			uint32_t a = rd32(p + 0xa0u);
			if (a && n < DO_MAXBUF) {
				bufp[n] = p;
				obj[n++] = a;
			}
		}
	}
	uint32_t scene = rd32(FFXI_POSE_CAMERA + RD),
		 cam = scene ? rd32(scene + 0x50u) : 0;
	float cx = cam ? rdf32(cam + 0x44u) : 0.0f,
	      cz = cam ? rdf32(cam + 0x4cu) : 0.0f;
	float ox = rdf32(DO_ORG_X + RD), oz = rdf32(DO_ORG_Z + RD);
	struct DoAcc *A = &g_do_acc;
	++A->frames;
	A->buffers += buffers;
	A->objects += (uint32_t)n;
	A->max_objects = (uint32_t)n > A->max_objects ? (uint32_t)n :
							A->max_objects;
	for (int i = 0; i < n; ++i) {
		int st = do_state(obj[i]), ty = rd8(bufp[i] + 0xeeu) & 7;
		++A->cls[st];
		++A->typ[ty];
		A->typ_hit[ty] += st >= DO_S_OVER;
		float dx = rdf32(obj[i] + 0x34u) - cx,
		      dz = rdf32(obj[i] + 0x3cu) - cz;
		cd2[i] = dx * dx + dz * dz;
	}
	/*
	 * By the bucket origin: the first 15 objects in bucket order, the
	 * order of the game's third pass.
	 */
	int na = n < DO_NEAREST ? n : DO_NEAREST;
	A->org_n += (uint32_t)na;
	for (int i = 0; i < na; ++i)
		++A->org_s[do_state(obj[i])];
	/* By the camera: the 15 smallest distances. */
	int pick[DO_NEAREST], np = dispobj_nearest(cd2, n, DO_NEAREST, pick);
	A->cam_n += (uint32_t)np;
	for (int i = 0; i < np; ++i) {
		++A->cam_s[do_state(obj[pick[i]])];
		for (int k = 0; k < na; ++k)
			if (k == pick[i])
				++A->same;
	}
	float dx = ox - cx, dz = oz - cz;
	A->org_cam_d2 += (double)(dx * dx + dz * dz);
	++A->org_cam_n;
	g_do_last[0][0] = ox;
	g_do_last[0][1] = oz;
	g_do_last[1][0] = cx;
	g_do_last[1][1] = cz;
#if defined(FFXI_REF_PLAYER) && defined(FFXI_REF_TARGET) && \
	defined(FFXI_ACTOR_TABLE)
	uint32_t pl = pe_ref_actor(FFXI_REF_PLAYER),
		 tg = pe_ref_actor(FFXI_REF_TARGET);
	if (rd32(FFXI_REF_PLAYER + RD + 8u))
		pl ? ++A->pl_have : ++A->pl_miss;
	if (rd32(FFXI_REF_TARGET + RD + 8u))
		tg ? ++A->tg_have : ++A->tg_miss;
	if (pl) {
		g_do_last[2][0] = rdf32(pl + 0x34u);
		g_do_last[2][1] = rdf32(pl + 0x3cu);
		g_do_last_player = 1;
		++A->org_known;
		A->org_is_player += g_do_last[2][0] == ox &&
				    g_do_last[2][1] == oz;
	}
#endif
	uint32_t listed = 0;
	for (uint32_t a = rd32(FFXI_ACTOR_LIST + RD); a && listed < 4096;
	     a = rd32(a + 0x54u))
		++listed;
	A->listed += listed;
}

static void do_w_put(Guest *g)
{
	do_sample();
	g_do_in_put = 1;
	rt_orig_dispobj_put(g);
	g_do_in_put = 0;
	g_do_acc.after += rd32(DO_COUNT + RD);
}

/* The wraps the switches ask for. Set between frames. */
static void do_wire(void)
{
	rt_wrap_dispobj_cap = g_do_on ? do_w_cap : NULL;
	rt_wrap_dispobj_put = g_do_count ? do_w_put : NULL;
	rt_wrap_dispobj_new = g_do_count ? do_w_new : NULL;
	rt_wrap_dispobj_del = g_do_count ? do_w_del : NULL;
	rt_wrap_dispobj_ondraw = g_do_count ? do_w_ondraw : NULL;
	rt_wrap_dispobj_origin = g_do_cam ? do_w_origin : NULL;
}

static void dispobj_log(void)
{
	static uint64_t last;
	uint64_t now = rt_monotonic_ns() / 1000000ull;
	if (!last)
		last = now;
	if (now - last < 5000)
		return;
	struct DoAcc *A = &g_do_acc;
	double secs = (now - last) / 1000.0, f = A->frames ? A->frames : 1.0;
	char line[1200];
	int o = snprintf(
		line, sizeof(line),
		"[dispobj] %.1f s, %u frames: buffers %.1f, objects %.1f (most %u, %.1f after PutDisplayList), actors in the list %.1f; "
		"objects' OnDraw: drawn %.1f, over Config 60's cap %.1f, hidden %.1f, none %.1f",
		secs, A->frames, A->buffers / f, A->objects / f, A->max_objects,
		A->after / f, A->listed / f, A->cls[DO_S_DRAWN] / f,
		A->cls[DO_S_OVER] / f, A->cls[DO_S_HIDDEN] / f,
		A->cls[DO_S_NONE] / f);
	double on = A->org_n ? A->org_n / f : 0.0,
	       cn = A->cam_n ? A->cam_n / f : 0.0;
	o += snprintf(
		line + o, sizeof(line) - (size_t)o,
		"; the %.1f nearest by the origin: reach the counter %.1f (drawn %.1f), hidden %.1f, none %.1f; the %.1f nearest by "
		"the camera: reach the counter %.1f (drawn %.1f), hidden %.1f, none %.1f; %.1f of both",
		on, (A->org_s[DO_S_OVER] + A->org_s[DO_S_DRAWN]) / f,
		A->org_s[DO_S_DRAWN] / f, A->org_s[DO_S_HIDDEN] / f,
		A->org_s[DO_S_NONE] / f, cn,
		(A->cam_s[DO_S_OVER] + A->cam_s[DO_S_DRAWN]) / f,
		A->cam_s[DO_S_DRAWN] / f, A->cam_s[DO_S_HIDDEN] / f,
		A->cam_s[DO_S_NONE] / f, A->same / f);
	o += snprintf(
		line + o, sizeof(line) - (size_t)o,
		"; ObjectNew %.1f calls a second, %.2f making an actor (%.2f in PutDisplayList), delete %.2f (%.2f in it); cap %d (the game's %d)%s%s; origin (%.1f, %.1f), "
		"camera (%.1f, %.1f)%s, %.1f from it; the player's object missing in %u of %u frames, the target's in %u of %u",
		A->new_all / secs, A->new_made / secs, A->new_put / secs,
		A->del_all / secs, A->del_put / secs, do_cap_now(),
		(int)rd32(FFXI_DISPOBJ_CAP_CFG + RD),
		g_do_on ? " lever on" : "", g_do_cam ? ", dispobjcam on" : "",
		g_do_last[0][0], g_do_last[0][1], g_do_last[1][0],
		g_do_last[1][1],
		g_do_last_player ?
			(A->org_known && A->org_is_player == A->org_known ?
				 ", the player's place the same" :
				 ", the player's place not the origin") :
			"",
		A->org_cam_n ? sqrt(A->org_cam_d2 / A->org_cam_n) : 0.0,
		A->pl_miss, A->pl_have + A->pl_miss, A->tg_miss,
		A->tg_have + A->tg_miss);
	o += snprintf(line + o, sizeof(line) - (size_t)o,
		      "; objects by buffer type (reaching the counter):");
	for (int t = 0; t < 8; ++t)
		if (A->typ[t])
			o += snprintf(line + o, sizeof(line) - (size_t)o,
				      " %d: %.1f (%.1f)", t, A->typ[t] / f,
				      A->typ_hit[t] / f);
	fprintf(stderr, "%s\n", line);
	memset(A, 0, sizeof(*A));
	last = now;
}

static void dispobj_frame(void)
{
	g_do_nrec = 0;
	if (g_do_count)
		dispobj_log();
}

static int dispobj_set(int on)
{
	g_do_on = on != 0;
	do_wire();
	return 0;
}
static int dispobjcam_set(int on)
{
	g_do_cam = on != 0;
	do_wire();
	return 0;
}

static void dispobj_setup(void)
{
	g_do_count = pe_env("FFXI_DISPOBJ_COUNT", 0, 1, 0);
#if defined(FFXI_WII)
	g_do_on = pe_env("FFXI_DISPOBJ", 0, 1, 1);
#else
	g_do_on = pe_env("FFXI_DISPOBJ", 0, 1, 0);
#endif
	g_do_cam = pe_env("FFXI_DISPOBJCAM", 0, 1, 0);
	g_do_max_set = getenv("FFXI_DISPOBJ_MAX") &&
		       *getenv("FFXI_DISPOBJ_MAX");
	g_do_max = pe_env("FFXI_DISPOBJ_MAX", 1, 254, 15);
	do_wire();
	if (g_do_count || g_do_on || g_do_cam)
		fprintf(stderr,
			"[dispobj] the PS2's object cap: %s, count %s, bucket origin %s (FFXI_DISPOBJ, FFXI_DISPOBJCAM, "
			"FFXI_DISPOBJ_COUNT)\n",
			g_do_on ? "on" : "off", g_do_count ? "on" : "off",
			g_do_cam ? "the camera's eye" : "the player's");
}
#else
static void dispobj_frame(void)
{
}
static int dispobj_set(int on)
{
	(void)on;
	return -1;
}
static int dispobjcam_set(int on)
{
	(void)on;
	return -1;
}
static void dispobj_setup(void)
{
	if (getenv("FFXI_DISPOBJ") || getenv("FFXI_DISPOBJCAM") ||
	    getenv("FFXI_DISPOBJ_COUNT"))
		fprintf(stderr,
			"[dispobj] build %s has no PutDisplayList wraps: FFXI_DISPOBJ does nothing\n",
			FFXI_BUILD);
}
#endif
