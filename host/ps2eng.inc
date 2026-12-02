/*
 * The PS2 client's engine behaviours. Included by host64.c through
 * ps2limits.inc. The PS2 client and this one come from one source tree;
 * where the PS2's engine did less work under load, these hooks make this
 * one do the same. ps2eng.h decides (tests/wii/ps2eng_test.c tests it);
 * this file reads the guest for it.
 *
 * Every behaviour has a switch, read once at start and logged.
 * FFXI_PS2_ENGINE=1 turns all on; each switch overrides it. While any is
 * on, a [ps2eng] line every 5 s counts what each did.
 *
 * The ps2_frame hook sits in the main loop just before the call that runs
 * every task (the actors' draws and the effects among them). Each frame
 * starts there: the player and their target are found, the counters roll
 * and the log is written.
 */
#include "ps2eng.h"
/* FFXI_PS2_ENGINE=1 turns every behaviour on. */
#define PE_DEFAULT_ON \
	(getenv("FFXI_PS2_ENGINE") && getenv("FFXI_PS2_ENGINE")[0] == '1')

/*
 * Whether to log a behaviour that is off, or a switch whose hook this
 * build lacks: with the PS2's limits on, or when the switch is set.
 */
static inline int pe_loud(const char *name)
{
	return xi_ps2_limits() || getenv(name);
}

/* A switch: def when unset or empty, else its value clamped to lo..hi. */
static inline int pe_env(const char *name, int lo, int hi, int def)
{
	const char *e = getenv(name);
	if (!e || !*e)
		return def;
	int v = atoi(e);
	return v < lo ? lo : v > hi ? hi : v;
}

static inline double pe_envf(const char *name, double lo, double hi, double def)
{
	const char *e = getenv(name);
	if (!e || !*e)
		return def;
	double v = atof(e);
	return v < lo ? lo : v > hi ? hi : v;
}

#if defined(FFXI_HOOK_PS2_FRAME)
#define HAVE_PS2ENG_FRAME 1
extern GuestFn rt_hook_ps2_frame;
static uint32_t g_pe_frames; /* frames since the last [ps2eng] line */
static uint64_t g_pe_now_ms; /* this frame's start */
static int g_pe_any; /* a behaviour is on: the frame hook is set */

/*
 * The actor an actor reference ({vtable, index, server id}) names, found
 * as the game finds it: the buffer at the index if it is live and has the
 * same id, else a search of all 0x900 entries. The game then writes the
 * found index back into the reference; this writes nothing. 0 where the
 * game finds none too.
 */
#if defined(FFXI_ACTOR_TABLE)
static inline uint32_t pe_ref_actor(uint32_t ref)
{
	uint32_t idx = rd32(ref + RD + 4u), id = rd32(ref + RD + 8u);
	/* Id 0 is the empty reference. */
	if (idx >= 0x900u || !id)
		return 0;
	uint32_t buf = rd32(FFXI_ACTOR_TABLE + RD + 4u * idx);
	if (!buf)
		return 0;
	if (((rd32(buf + 0x120u) >> 9) & 1u) && rd32(buf + 0x78u) == id)
		return rd32(buf + 0xa0u);
	for (uint32_t i = 0; i < 0x900u; ++i) {
		uint32_t b = rd32(FFXI_ACTOR_TABLE + RD + 4u * i);
		if (b && ((rd32(b + 0x120u) >> 9) & 1u) &&
		    rd32(b + 0x78u) != 0x4000000u && rd32(b + 0x78u) == id)
			return rd32(b + 0xa0u);
	}
	return 0;
}
#endif

/*
 * The pressure (ps2eng.h): frame times from this hook, and on the Wii the
 * pager's data-fault time. Measured while a behaviour that reads it is on.
 * FFXI_PS2_FRAME_ROOM/_SLOW (ms, 50/150) and FFXI_PS2_FAULT_ROOM/_SLOW (ms
 * a second, 100/400) set it.
 */
#if defined(FFXI_WII)
#include "mmu_wii.h" /* xi_mmu_pressure */
#endif
static struct Ps2Pressure g_pe_pressure;
static int g_pe_pressure_on;

/*
 * The 2004 PS2 client's memory alert: no free block over 1 MB. On the Wii the
 * GX back end raises it for the textures' arena and for MEM2's room
 * (gfx_gx.c gfx_gx_mem_alert). FFXI_PS2_MEMALERT=0 ignores it.
 */
#if defined(FFXI_WII)
int gfx_gx_mem_alert(void) __attribute__((weak));
#endif
static int g_pe_memalert = -1;
static uint32_t g_pe_memalert_frames; /* frames under it, since the line */

static int pe_mem_alert(void)
{
	if (g_pe_memalert < 0)
		g_pe_memalert = pe_env("FFXI_PS2_MEMALERT", 0, 1, 1);
#if defined(FFXI_WII)
	return g_pe_memalert && gfx_gx_mem_alert && gfx_gx_mem_alert();
#else
	return 0;
#endif
}

static void pe_pressure_setup(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	ps2_pressure_init(&g_pe_pressure,
			  (float)pe_envf("FFXI_PS2_FRAME_ROOM", 0, 10000, 50),
			  (float)pe_envf("FFXI_PS2_FRAME_SLOW", 0, 10000, 150),
			  (float)pe_envf("FFXI_PS2_FAULT_ROOM", 0, 1000, 100),
			  (float)pe_envf("FFXI_PS2_FAULT_SLOW", 0, 1000, 400));
	g_pe_pressure_on = 1;
	fprintf(stderr,
		"[ps2eng] pressure: frames %.0f-%.0f ms (FFXI_PS2_FRAME_ROOM, _SLOW)"
#if defined(FFXI_WII)
		", the pager's data faults %.0f-%.0f ms a second (FFXI_PS2_FAULT_ROOM, _SLOW)"
#endif
		"; alert at the slow end (the PS2's mem_alert or neck 9)\n",
		g_pe_pressure.frame_room_ms, g_pe_pressure.frame_slow_ms
#if defined(FFXI_WII)
		,
		g_pe_pressure.fault_room_ms, g_pe_pressure.fault_slow_ms
#endif
	);
}

/* 1: this build has a memory alert to follow */
static int pe_mem_alert_known(void)
{
	if (g_pe_memalert < 0)
		g_pe_memalert = pe_env("FFXI_PS2_MEMALERT", 0, 1, 1);
#if defined(FFXI_WII)
	return g_pe_memalert && gfx_gx_mem_alert;
#else
	return 0;
#endif
}

static void pe_pressure_frame(uint64_t now)
{
	if (!g_pe_pressure_on)
		return;
	int have = 0;
	uint32_t ms = 0;
#if defined(FFXI_WII)
	struct XiMmuPressure p;
	if (xi_mmu_pressure(&p)) {
		have = 1;
		ms = p.data_ms;
	}
#endif
	ps2_pressure_frame(&g_pe_pressure, now, have, ms);
	if (pe_mem_alert()) {
		g_pe_pressure.alert = 1;
		g_pe_pressure.level = 1.0f;
		g_pe_memalert_frames++;
	}
}

static int pe_pressure_log(char *out, size_t n)
{
	if (!g_pe_pressure_on)
		return 0;
	const struct Ps2Pressure *p = &g_pe_pressure;
	uint32_t mem = g_pe_memalert_frames;

	g_pe_memalert_frames = 0;
	if (p->have_rate)
		return snprintf(
			out, n,
			"; pressure %.2f%s (frames %.0f ms, faults %.0f ms/s, memory alert %u frames)",
			p->level, p->alert ? " alert" : "", p->frame_ms,
			p->fault_rate, mem);
	return snprintf(
		out, n,
		"; pressure %.2f%s (frames %.0f ms, memory alert %u frames)",
		p->level, p->alert ? " alert" : "", p->frame_ms, mem);
}
#endif

/*
 * Pose only drawn actors (FFXI_PS2_POSE). The wrap of KzObject's posing
 * passes every call through but the one from OnDraw's hidden path (the
 * return to FFXI_POSE_HIDDEN_RET). There, unless ps2_pose_keep keeps it,
 * it returns 1 without posing, and the object keeps its last pose, as
 * actors over the cap or behind the camera already do. FFXI_PS2_POSENEAR
 * is the near rule's distance (0 for none). The player and their target are
 * found once a frame, and again when their reference changes.
 *
 * On by default on the Wii, near 0: the PS2's SysDraw never calls OnDraw
 * for a clipped actor, so it is never posed.
 */
#if defined(HAVE_PS2ENG_FRAME) && defined(FFXI_WRAP_POSE) &&          \
	defined(FFXI_POSE_HIDDEN_RET) && defined(FFXI_ACTOR_TABLE) && \
	defined(FFXI_REF_PLAYER) && defined(FFXI_REF_TARGET) &&       \
	defined(FFXI_POSE_CAMERA) && defined(FFXI_FX_FULL)
#define HAVE_PS2ENG_POSE 1
extern GuestFn rt_wrap_pose;
extern const GuestFn rt_orig_pose;
static int g_pose_on;
static float g_pose_near2;
/* The actors the references named when last read, and their index, id. */
static uint32_t g_pose_player, g_pose_target;
static uint32_t g_pose_player_ref[2], g_pose_target_ref[2];
static int g_pose_player_known;

/* The actor a reference names, looked up again when it changes. */
static uint32_t pe_ref_cached(uint32_t ref, uint32_t seen[2], uint32_t *actor,
			      int force)
{
	uint32_t idx = rd32(ref + RD + 4u), id = rd32(ref + RD + 8u);
	if (force || idx != seen[0] || id != seen[1]) {
		seen[0] = idx;
		seen[1] = id;
		*actor = pe_ref_actor(ref);
	}
	return *actor;
}
static uint32_t g_pose_hidden, g_pose_by[PS2_POSE_REASONS]; /* per line */

static void pe_pose(Guest *g)
{
	if (rd32(g->esp) - RD != FFXI_POSE_HIDDEN_RET) {
		rt_orig_pose(g);
		return;
	}
	uint32_t obj = g->ecx, actor = rt_arg(g, 0), world = rt_arg(g, 1);
	g_pose_player_known = pe_ref_cached(FFXI_REF_PLAYER, g_pose_player_ref,
					    &g_pose_player, 0) != 0;
	pe_ref_cached(FFXI_REF_TARGET, g_pose_target_ref, &g_pose_target, 0);
	struct Ps2PoseIn in;
	in.actor = actor;
	in.player = g_pose_player;
	in.target = g_pose_target;
	in.player_known = g_pose_player_known;
	in.event = rd8(FFXI_FX_FULL + RD) != 0;
	/* XiActor's caster and target attachments. */
	in.attached = actor && (rd32(actor + 0x68u) || rd32(actor + 0x6cu));
	in.posed = (rd32(obj + 0x30u) & 0x10u) != 0;
	in.near2 = g_pose_near2;
	in.dist2 = NAN;
	uint32_t scene = rd32(FFXI_POSE_CAMERA + RD),
		 cam = scene ? rd32(scene + 0x50u) : 0;
	if (cam && world && g_pose_near2 > 0.0f) {
		/* The camera's eye to the matrix's place. */
		float dx = rdf32(world + 0x30u) - rdf32(cam + 0x44u),
		      dy = rdf32(world + 0x34u) - rdf32(cam + 0x48u),
		      dz = rdf32(world + 0x38u) - rdf32(cam + 0x4cu);
		in.dist2 = dx * dx + dy * dy + dz * dz;
	}
	int r = ps2_pose_keep(&in);
	g_pose_hidden++;
	g_pose_by[r]++;
	if (r != PS2_POSE_SKIP) {
		rt_orig_pose(g);
		return;
	}
	rt_return(g, (g->eax & ~0xffu) | 1u, 16);
}

static void pe_pose_frame(void)
{
	if (!g_pose_on)
		return;
	/* Again each frame: entries move under the same reference. */
	g_pose_player_known = pe_ref_cached(FFXI_REF_PLAYER, g_pose_player_ref,
					    &g_pose_player, 1) != 0;
	pe_ref_cached(FFXI_REF_TARGET, g_pose_target_ref, &g_pose_target, 1);
}

static int pe_pose_log(char *out, size_t n)
{
	if (!g_pose_on)
		return 0;
	int o = snprintf(out, n,
			 "; poses hidden %u, skipped %u (kept:", g_pose_hidden,
			 g_pose_by[PS2_POSE_SKIP]);
	for (int r = 1; r < PS2_POSE_REASONS && o < (int)n; ++r)
		o += snprintf(out + o, n - (size_t)o, " %s %u",
			      ps2_pose_reason(r), g_pose_by[r]);
	if (o < (int)n)
		o += snprintf(out + o, n - (size_t)o, ")");
	g_pose_hidden = 0;
	memset(g_pose_by, 0, sizeof(g_pose_by));
	return o;
}

static void pe_pose_setup(void)
{
#if defined(FFXI_WII)
	g_pose_on = pe_env("FFXI_PS2_POSE", 0, 1, 1);
	double near_ = pe_envf("FFXI_PS2_POSENEAR", 0.0, 1000.0, 0.0);
#else
	g_pose_on = pe_env("FFXI_PS2_POSE", 0, 1, PE_DEFAULT_ON);
	double near_ = pe_envf("FFXI_PS2_POSENEAR", 0.0, 1000.0, 30.0);
#endif
	g_pose_near2 = (float)(near_ * near_);
	if (g_pose_on) {
		rt_wrap_pose = pe_pose;
		g_pe_any = 1;
	}
	if (g_pose_on || pe_loud("FFXI_PS2_POSE"))
		fprintf(stderr, "[ps2eng] pose only drawn actors: %s\n",
			g_pose_on ?
				"on: the hidden path of XiSkeletonActor::OnDraw keeps the last pose unless the actor is the "
				"player, their target, has effects attached, was never posed or is near (FFXI_PS2_POSE=0 off)" :
				"off, hidden actors are posed as the PC does (FFXI_PS2_POSE=1 on)");
	if (g_pose_on)
		fprintf(stderr,
			"[ps2eng]   near: %.1f (FFXI_PS2_POSENEAR; 0 none)\n",
			near_);
}
#else
static inline void pe_pose_frame(void)
{
}
static inline int pe_pose_log(char *out, size_t n)
{
	(void)out;
	(void)n;
	return 0;
}
static void pe_pose_setup(void)
{
	if (pe_loud("FFXI_PS2_POSE"))
		fprintf(stderr,
			"[ps2eng] build %s has no pose wrap: FFXI_PS2_POSE does nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * Effect density by load (FFXI_PS2_FXDENSITY, FFXI_PS2_FXMIN). The wrap of
 * Config 59's getter (cdecl, the factor in st(0)) scales its result by
 * ps2_fx_factor of the pressure: 1 with none, FFXI_PS2_FXMIN (0.3) at full.
 * During events the game returns 1.0 and nothing is scaled. The factor is
 * set once a frame, so every effect in a frame sees the same one.
 */
#if defined(HAVE_PS2ENG_FRAME) && defined(FFXI_WRAP_FX_DENSITY) && \
	defined(FFXI_FX_FULL)
#define HAVE_PS2ENG_FX 1
extern GuestFn rt_wrap_fx_density;
extern const GuestFn rt_orig_fx_density;
static int g_fx_on;
/* The frame's factor, and the lowest since the last line. */
static float g_fx_min = 0.3f, g_fx_factor = 1.0f, g_fx_low = 1.0f;
static uint32_t g_fx_calls, g_fx_scaled; /* since the last line */

static void pe_fx_density(Guest *g)
{
	rt_orig_fx_density(g);
	g_fx_calls++;
	if (g_fx_factor >= 1.0f || rd8(FFXI_FX_FULL + RD))
		return;
	double v = fpop(g);
	fpush(g, v * g_fx_factor);
	g_fx_scaled++;
}

static void pe_fx_frame(void)
{
	if (!g_fx_on)
		return;
	g_fx_factor = ps2_fx_factor(g_pe_pressure.level, g_fx_min);
	g_fx_low = g_fx_factor < g_fx_low ? g_fx_factor : g_fx_low;
}

static int pe_fx_log(char *out, size_t n)
{
	if (!g_fx_on)
		return 0;
	int o = snprintf(out, n,
			 "; fx x%.2f (lowest %.2f), %u of %u reads scaled",
			 g_fx_factor, g_fx_low, g_fx_scaled, g_fx_calls);
	g_fx_low = g_fx_factor;
	g_fx_calls = g_fx_scaled = 0;
	return o;
}

static void pe_fx_setup(void)
{
	g_fx_on = pe_env("FFXI_PS2_FXDENSITY", 0, 1, PE_DEFAULT_ON);
	g_fx_min = (float)pe_envf("FFXI_PS2_FXMIN", PS2_FX_MIN_FLOOR, 1.0, 0.3);
	if (g_fx_on) {
		pe_pressure_setup();
		rt_wrap_fx_density = pe_fx_density;
		g_pe_any = 1;
	}
	if (g_fx_on)
		fprintf(stderr,
			"[ps2eng] effect density by load: on, Config 59's factor times 1 down to %.2f as the pressure "
			"rises (FFXI_PS2_FXMIN; FFXI_PS2_FXDENSITY=0 off)\n",
			g_fx_min);
	else if (pe_loud("FFXI_PS2_FXDENSITY"))
		fprintf(stderr,
			"[ps2eng] effect density by load: off, Config 59's factor as it is (FFXI_PS2_FXDENSITY=1 on)\n");
}
#else
static inline void pe_fx_frame(void)
{
}
static inline int pe_fx_log(char *out, size_t n)
{
	(void)out;
	(void)n;
	return 0;
}
static void pe_fx_setup(void)
{
	if (pe_loud("FFXI_PS2_FXDENSITY"))
		fprintf(stderr,
			"[ps2eng] build %s has no fx_density wrap: FFXI_PS2_FXDENSITY does nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * The PS2's "magic skip" (FFXI_PS2_MAGICSKIP). The magic_skip hook sits in
 * XiControlActor::UseMagic at the test of its check's result (al; esi the
 * caster, edi the status). Where ps2_magic_decide says skip, al becomes 0
 * and the game takes its own refusal: the cast cleared, the status
 * destroyed (which puts its battle messages and drops its locks). No effect
 * is loaded or run. The status's result block (+0xc) holds the caster's id
 * at +8, the kind at +0xc, the target count at +0x1c, its room at +0x64,
 * and the 0x34-byte target entries at +0x20 (id at +4).
 */
#if defined(HAVE_PS2ENG_FRAME) && defined(FFXI_HOOK_MAGIC_SKIP) && \
	defined(FFXI_ACTOR_TABLE) && defined(FFXI_REF_PLAYER)
#define HAVE_PS2ENG_MAGIC 1
extern GuestFn rt_hook_magic_skip;
static int g_magic_on;
static uint32_t g_magic_by[PS2_MAGIC_REASONS]; /* since the last line */

static void pe_magic(Guest *g)
{
	if (!(g->eax & 0xffu)) /* the game refuses it itself */
		return;
	struct Ps2MagicIn in;
	memset(&in, 0, sizeof(in));
	in.alert = g_pe_pressure.alert;
	uint32_t player = pe_ref_actor(FFXI_REF_PLAYER), status = g->edi;
	in.player_id = player ? rd32(FFXI_REF_PLAYER + RD + 8u) : 0;
	in.caster_is_player = player && g->esi == player;
	uint32_t r = status ? rd32(status + 0xcu) : 0;
	in.have_result = r != 0;
	if (r) {
		in.caster_id = rd32(r + 8u);
		in.kind = rd32(r + 0xcu);
		int count = (int16_t)rd16(r + 0x1cu),
		    room = (int16_t)rd16(r + 0x64u);
		uint32_t entries = rd32(r + 0x20u);
		int n = count < room ? count : room;
		n = !entries || n < 0	  ? 0 :
		    n > PS2_MAGIC_TARGETS ? PS2_MAGIC_TARGETS :
					    n;
		for (int i = 0; i < n; ++i)
			in.target_id[i] =
				rd32(entries + 0x34u * (uint32_t)i + 4u);
		in.targets = n;
	}
	int d = ps2_magic_decide(&in);
	g_magic_by[d]++;
	if (d == PS2_MAGIC_SKIP)
		g->eax &= ~0xffu;
}

static int pe_magic_log(char *out, size_t n)
{
	if (!g_magic_on)
		return 0;
	int o = snprintf(
		out, n, "; magic skipped %u (run:", g_magic_by[PS2_MAGIC_SKIP]);
	for (int r = 1; r < PS2_MAGIC_REASONS && o < (int)n; ++r)
		o += snprintf(out + o, n - (size_t)o, " %s %u",
			      ps2_magic_reason(r), g_magic_by[r]);
	if (o < (int)n)
		o += snprintf(out + o, n - (size_t)o, ")");
	memset(g_magic_by, 0, sizeof(g_magic_by));
	return o;
}

static void pe_magic_setup(void)
{
	g_magic_on = pe_env("FFXI_PS2_MAGICSKIP", 0, 1, PE_DEFAULT_ON);
	if (g_magic_on) {
		pe_pressure_setup();
		rt_hook_magic_skip = pe_magic;
		g_pe_any = 1;
	}
	if (g_magic_on || pe_loud("FFXI_PS2_MAGICSKIP"))
		fprintf(stderr, "[ps2eng] magic skip: %s\n",
			g_magic_on ?
				"on: under alert, others' actions on others through UseMagic (spells, abilities, items, ranged "
				"attacks, mob TP moves; not weapon skills) show no effect (their messages are put; the PS2's "
				"UseMagic \"magic skip\"; FFXI_PS2_MAGICSKIP=0 off)" :
				"off, every action's effect is shown (FFXI_PS2_MAGICSKIP=1 on)");
}
#else
static inline int pe_magic_log(char *out, size_t n)
{
	(void)out;
	(void)n;
	return 0;
}
static void pe_magic_setup(void)
{
	if (pe_loud("FFXI_PS2_MAGICSKIP"))
		fprintf(stderr,
			"[ps2eng] build %s has no magic_skip hook: FFXI_PS2_MAGICSKIP does nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * Effects in a fixed budget (FFXI_PS2_FXBUDGET). Two wraps:
 *   fx_elem_alloc  the element allocator runs as it is; its block is noted
 *                  as in the effects' heap (the second pair of
 *                  FFXI_HEAP_RANGES) or not, a fallback.
 *   fx_generate    ElemGenerate, called from the generators' two spawn
 *                  loops or from footsteps while the budget is full,
 *                  returns 0 without running. Every other call runs.
 * Nothing here makes an allocation fail (ps2eng.h says why).
 * FFXI_PS2_FXPROBE (ms, 500) is how often a spawn goes through while full.
 */
#if defined(HAVE_PS2ENG_FRAME) && defined(FFXI_WRAP_FX_ELEM_ALLOC) &&    \
	defined(FFXI_WRAP_FX_GENERATE) && defined(FFXI_FX_SPAWN_RET1) && \
	defined(FFXI_FX_SPAWN_RET2) && defined(FFXI_FX_FOOT_RET) &&      \
	defined(FFXI_HEAP_RANGES)
#define HAVE_PS2ENG_BUDGET 1
extern GuestFn rt_wrap_fx_elem_alloc, rt_wrap_fx_generate;
extern const GuestFn rt_orig_fx_elem_alloc, rt_orig_fx_generate;
static int g_budget_on;
static struct Ps2FxBudget g_budget;
/* Since the last line, except fell_all. */
static uint32_t g_budget_elems, g_budget_fell, g_budget_spawns;
static uint32_t g_budget_refused, g_budget_fell_all;

static void pe_fx_elem_alloc(Guest *g)
{
	rt_orig_fx_elem_alloc(g);
	uint32_t p = g->eax;
	if (!p)
		return;
	uint32_t lo = rd32(FFXI_HEAP_RANGES + RD + 8u),
		 hi = rd32(FFXI_HEAP_RANGES + RD + 12u);
	int in = p >= lo && p < hi;
	g_budget_elems++;
	if (!in) {
		g_budget_fell++;
		g_budget_fell_all++;
	}
	ps2_fxbudget_alloc(&g_budget, in, g_pe_now_ms);
}

static void pe_fx_generate(Guest *g)
{
	uint32_t ret = rd32(g->esp) - RD;
	if (ret == FFXI_FX_SPAWN_RET1 || ret == FFXI_FX_SPAWN_RET2 ||
	    ret == FFXI_FX_FOOT_RET) {
		g_budget_spawns++;
		if (!ps2_fxbudget_spawn(&g_budget, g_pe_now_ms)) {
			g_budget_refused++;
			rt_return(g, g->eax & ~0xffu, 4);
			return;
		}
	}
	rt_orig_fx_generate(g);
}

static int pe_budget_log(char *out, size_t n)
{
	if (!g_budget_on)
		return 0;
	int o = snprintf(
		out, n,
		"; elements %u, fell back %u (%u in all), spawns %u, refused %u%s",
		g_budget_elems, g_budget_fell, g_budget_fell_all,
		g_budget_spawns, g_budget_refused,
		g_budget.full ? " (full)" : "");
	g_budget_elems = g_budget_fell = g_budget_spawns = g_budget_refused = 0;
	return o;
}

static void pe_budget_setup(void)
{
	g_budget_on = pe_env("FFXI_PS2_FXBUDGET", 0, 1, PE_DEFAULT_ON);
	g_budget.probe_ms = (uint32_t)pe_env("FFXI_PS2_FXPROBE", 1, 60000, 500);
	if (g_budget_on) {
		rt_wrap_fx_elem_alloc = pe_fx_elem_alloc;
		rt_wrap_fx_generate = pe_fx_generate;
		g_pe_any = 1;
	}
	if (g_budget_on)
		fprintf(stderr,
			"[ps2eng] effects in a budget: on, once an element falls back into the Data heap the repeating "
			"generators' spawns are refused until one lands in the effects' heap again (a spawn let through every %u ms, "
			"FFXI_PS2_FXPROBE; FFXI_PS2_FXBUDGET=0 off)\n",
			g_budget.probe_ms);
	else if (pe_loud("FFXI_PS2_FXBUDGET"))
		fprintf(stderr,
			"[ps2eng] effects in a budget: off, elements fall back into the Data heap as the PC's do "
			"(FFXI_PS2_FXBUDGET=1 on)\n");
}
#else
static inline int pe_budget_log(char *out, size_t n)
{
	(void)out;
	(void)n;
	return 0;
}
static void pe_budget_setup(void)
{
	if (pe_loud("FFXI_PS2_FXBUDGET"))
		fprintf(stderr,
			"[ps2eng] build %s has no fx_elem_alloc/fx_generate wraps: FFXI_PS2_FXBUDGET does nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * Time-sliced opens (FFXI_PS2_OPENS). The opens_gate hook sits in the load
 * task's per-frame function, at its test of "still reading" (al; esi the
 * task: +0x38 the read's buffer, +0x3c cancelled). When the read is done,
 * the task is not cancelled and has its buffer, ps2_opens_allow decides.
 * PS2_OPEN_WAIT makes al 1, so the task returns as if still reading and
 * comes back next frame; the parse runs then. The reads are not gated:
 * they run in the background, and the open is the spike.
 *
 *   FFXI_PS2_OPENS          opens a frame (1, the PS2's; 0 off)
 *   FFXI_PS2_OPENS_WAIT     the longest a task waits (ms, 1000)
 *   FFXI_PS2_OPENS_HOLD     seconds after a zone-in with no gate (30)
 *   FFXI_PS2_OPENS_BACKLOG  no gate once this many waited last frame (8)
 *   FFXI_PS2_OPENS_BUSY     no gate while the game's load counter is at
 *                           this or more (16; the game's cap is 17 tasks)
 * Events are never gated. The counts reset in ps2_frame.
 */
#if defined(HAVE_PS2ENG_FRAME) && defined(FFXI_HOOK_OPENS_GATE) && \
	defined(FFXI_FX_FULL) && defined(FFXI_LOAD_INFLIGHT)
#define HAVE_PS2ENG_OPENS 1
extern GuestFn rt_hook_opens_gate;
static struct Ps2Opens g_opens;
static uint32_t g_opens_hold_ms = 30000;
static uint64_t g_opens_hold_until;
static uint32_t g_opens_by[PS2_OPEN_REASONS]; /* since the last line */
static uint32_t g_opens_deferred_frames; /* frames with a task told to wait */
static int g_opens_flight_most; /* the game's counter's highest, per line */

static void pe_opens_gate(Guest *g)
{
	if (g->eax & 0xffu) /* still reading */
		return;
	uint32_t task = g->esi;
	/* The clock, not the frame's start, so a wait ends even mid-frame. */
	uint64_t now = rt_monotonic_ns() / 1000000ull;
	/* Cancelled, or no buffer: the game's own paths. Drop its entry. */
	if (rd8(task + 0x3cu) || !rd32(task + 0x38u)) {
		ps2_opens_forget(&g_opens, task, now);
		return;
	}
	struct Ps2OpenIn in;
	in.hold = now < g_opens_hold_until;
	in.event = rd8(FFXI_FX_FULL + RD) != 0;
	in.in_flight = (int32_t)rd32(FFXI_LOAD_INFLIGHT + RD);
	in.alert = pe_mem_alert();
	g_opens_flight_most = in.in_flight > g_opens_flight_most ?
				      in.in_flight :
				      g_opens_flight_most;
	int r = ps2_opens_allow(&g_opens, task, now, &in);
	g_opens_by[r]++;
	if (r == PS2_OPEN_WAIT)
		g->eax |= 1u;
}

static int g_opens_hooked;

static void pe_opens_frame(void)
{
	if (!g_opens_hooked)
		return;
	static uint64_t zone_when;
	uint8_t b[4];
	uint64_t when = 0;
	/* The hold runs from the zone-in packet's arrival. */
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) &&
	    when != zone_when) {
		zone_when = when;
		g_opens_hold_until =
			(when ? when : g_pe_now_ms) + g_opens_hold_ms;
	}
	g_opens_deferred_frames += g_opens.waited > 0;
	ps2_opens_frame(&g_opens);
}

static int pe_opens_log(char *out, size_t n)
{
	if (!g_opens_hooked)
		return 0;
	int o = snprintf(
		out, n,
		"; opens: deferrals %u (tasks %u) in %u frames, longest wait %u ms, loads at most %d (opened:",
		g_opens_by[PS2_OPEN_WAIT], g_opens.tasks,
		g_opens_deferred_frames, g_opens.longest_ms,
		g_opens_flight_most);
	for (int r = 0; r < PS2_OPEN_REASONS && o < (int)n; ++r)
		if (r != PS2_OPEN_WAIT && r != PS2_OPEN_OFF)
			o += snprintf(out + o, n - (size_t)o, " %s %u",
				      ps2_open_reason(r), g_opens_by[r]);
	if (o < (int)n)
		o += snprintf(out + o, n - (size_t)o, ")%s",
			      g_pe_now_ms < g_opens_hold_until ? " (hold)" :
								 "");
	memset(g_opens_by, 0, sizeof(g_opens_by));
	g_opens_deferred_frames = 0;
	g_opens.longest_ms = 0;
	g_opens.tasks = 0;
	g_opens_flight_most = 0;
	return o;
}

static void pe_opens_setup(void)
{
	g_opens.budget =
		pe_env("FFXI_PS2_OPENS", 0, 1000, PE_DEFAULT_ON ? 1 : 0);
	g_opens.max_wait_ms =
		(uint32_t)pe_env("FFXI_PS2_OPENS_WAIT", 0, 600000, 1000);
	g_opens_hold_ms =
		(uint32_t)pe_env("FFXI_PS2_OPENS_HOLD", 0, 3600, 30) * 1000u;
	g_opens.backlog =
		pe_env("FFXI_PS2_OPENS_BACKLOG", 0, PS2_OPENS_WAITING, 8);
	g_opens.busy = pe_env("FFXI_PS2_OPENS_BUSY", 0, 1000, 16);
	/* (with the gate off it still runs under the memory alert) */
	if (g_opens.budget || pe_mem_alert_known()) {
		rt_hook_opens_gate = pe_opens_gate;
		g_opens_hooked = 1;
		g_pe_any = 1;
	}
	if (g_opens.budget)
		fprintf(stderr,
			"[ps2eng] time-sliced opens: on, %d a frame (FFXI_PS2_OPENS; 0 off), a task waits at most %u ms "
			"(FFXI_PS2_OPENS_WAIT); no gate for %u s after a zone-in (FFXI_PS2_OPENS_HOLD), in events, once %d waited the "
			"frame before (FFXI_PS2_OPENS_BACKLOG), or while the game has %d loads under way (FFXI_PS2_OPENS_BUSY)\n",
			g_opens.budget, g_opens.max_wait_ms,
			g_opens_hold_ms / 1000u, g_opens.backlog, g_opens.busy);
	else if (pe_loud("FFXI_PS2_OPENS"))
		fprintf(stderr,
			"[ps2eng] time-sliced opens: off, every load opens the frame its read ends (FFXI_PS2_OPENS=1 "
			"on)\n");
}
#else
static inline void pe_opens_frame(void)
{
}
static inline int pe_opens_log(char *out, size_t n)
{
	(void)out;
	(void)n;
	return 0;
}
static void pe_opens_setup(void)
{
	if (pe_loud("FFXI_PS2_OPENS"))
		fprintf(stderr,
			"[ps2eng] build %s has no opens_gate hook: FFXI_PS2_OPENS does nothing\n",
			FFXI_BUILD);
}
#endif

#if defined(HAVE_PS2ENG_FRAME)
static void pe_log(uint64_t now)
{
	static uint64_t last;
	if (!last)
		last = now;
	if (now - last < 5000)
		return;
	char line[1024];
	int o = snprintf(line, sizeof(line), "[ps2eng] %.1f s, %u frames",
			 (now - last) / 1000.0, g_pe_frames);
	int (*const part[])(char *, size_t) = { pe_pressure_log, pe_pose_log,
						pe_fx_log,	 pe_magic_log,
						pe_budget_log,	 pe_opens_log };
	for (size_t i = 0; i < sizeof(part) / sizeof(part[0]); ++i) {
		o = o < (int)sizeof(line) ? o : (int)sizeof(line) - 1;
		o += part[i](line + o, sizeof(line) - (size_t)o);
	}
	fprintf(stderr, "%s\n", line);
	last = now;
	g_pe_frames = 0;
}

static void ps2_frame(Guest *g)
{
	(void)g;
	g_pe_now_ms = rt_monotonic_ns() / 1000000ull;
	g_pe_frames++;
	pe_pressure_frame(g_pe_now_ms);
	pe_pose_frame();
	pe_fx_frame();
	pe_opens_frame();
	resfree_frame();
	pe_log(g_pe_now_ms);
}
#endif

static void setup_ps2_engine(void)
{
	if (getenv("FFXI_PS2_POSEHIDDEN"))
		fprintf(stderr,
			"[ps2eng] FFXI_PS2_POSEHIDDEN does nothing: FFXI_PS2_POSE=1 skips hidden poses, =0 poses them\n");
	pe_pose_setup();
	pe_fx_setup();
	pe_magic_setup();
	pe_budget_setup();
	pe_opens_setup();
	resfree_setup();
#if defined(HAVE_PS2ENG_FRAME)
	if (g_pe_any || resfree_wanted())
		rt_hook_ps2_frame = ps2_frame;
#endif
}
