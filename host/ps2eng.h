/*
 * The PS2 client's engine behaviours, brought to this one. These are the
 * decisions host/ps2eng.inc makes in the game's hooks, kept apart from
 * guest memory so tests/wii/ps2eng_test.c can run them on the host. The
 * .inc gathers the facts. Names are the PS2 client's.
 */
#pragma once

#include <stdint.h>

/*
 * Pose only drawn actors.
 *
 * XiSkeletonActor::OnDraw poses an actor even when it does not draw it
 * (faded out, or failed the probe). The PS2 poses only inside the draw.
 * Posing makes the bone matrices; the motion's time moves in OnMove, not
 * here. Between draws the pose is read for the name's place, the target
 * arrow, effects attached to the actor and footsteps (within 30 of the
 * camera). Those fail only on an actor never posed.
 *
 * So these stay posed: the player, the player's target, an actor with
 * effects attached, one never posed, one within the near distance, and
 * everyone while an event holds full effects.
 */
enum {
	PS2_POSE_SKIP, /* not posed this frame */
	PS2_POSE_EVENT, /* an event (the game's full-effects byte) */
	PS2_POSE_PLAYER, /* the control actor */
	PS2_POSE_TARGET, /* the player's target: the arrow, the lock-on */
	PS2_POSE_EFFECTS, /* effects attached, as caster or target */
	PS2_POSE_UNPOSED, /* never posed: the EID points would fail */
	PS2_POSE_NEAR, /* within the near distance: footsteps, names */
	PS2_POSE_UNKNOWN, /* the player could not be found: nothing skipped */
	PS2_POSE_REASONS
};

struct Ps2PoseIn {
	/* The actor posed; the control actor and its target (0: none). */
	uint32_t actor, player, target;
	int player_known; /* the control actor was found this frame */
	int event; /* the game's full-effects byte */
	int attached; /* caster or target attachments */
	int posed; /* KzObject +0x30 bit 0x10: posed at least once */
	float dist2; /* squared distance to the camera */
	float near2; /* squared near distance, 0 for no near rule */
};

/* Returns PS2_POSE_SKIP, or the reason the actor is posed. */
static inline int ps2_pose_keep(const struct Ps2PoseIn *in)
{
	if (in->event)
		return PS2_POSE_EVENT;
	if (!in->player_known)
		return PS2_POSE_UNKNOWN;
	if (in->actor == in->player)
		return PS2_POSE_PLAYER;
	if (in->target && in->actor == in->target)
		return PS2_POSE_TARGET;
	if (in->attached)
		return PS2_POSE_EFFECTS;
	if (!in->posed)
		return PS2_POSE_UNPOSED;
	/* A NaN distance keeps it. */
	if (in->near2 > 0.0f && !(in->dist2 > in->near2))
		return PS2_POSE_NEAR;
	return PS2_POSE_SKIP;
}

static inline const char *ps2_pose_reason(int r)
{
	static const char *const N[PS2_POSE_REASONS] = { "skipped", "event",
							 "player",  "target",
							 "effects", "unposed",
							 "near",    "unknown" };
	return r >= 0 && r < PS2_POSE_REASONS ? N[r] : "?";
}

/*
 * The pressure: the PS2's mem_alert and average_neck, as this port
 * measures them.
 *
 * The PS2 sheds work when no free block of its Data heap is over 1 MB
 * (mem_alert) or when its frames run slow (average_neck >= 9, 150 ms). Here
 * the measures are the frame time, averaged over about 8 frames, and on the
 * Wii the pager's busy time on data faults per second, in windows of a
 * second. Each maps to 0 at or under its room and 1 at or over its slow.
 * The level is the larger. Alert is either one at its slow. A frame over
 * 2 s (a loading screen) counts as 2 s.
 */
struct Ps2Pressure {
	/* Settings: frame ms (default 50 and 150). */
	float frame_room_ms, frame_slow_ms;
	/* Settings: data-fault ms a second (default 100 and 400). */
	float fault_room_ms, fault_slow_ms;
	uint64_t last_ms; /* the previous frame's start, 0 for none */
	float frame_ms; /* the frame time, averaged */
	/* The pager's window: its start (0 for none) and the fault ms then. */
	uint64_t win_at;
	uint32_t win_ms;
	int have_rate;
	float fault_rate; /* data-fault ms a second, last whole window */
	float level; /* 0..1 */
	int alert;
};

static inline void ps2_pressure_init(struct Ps2Pressure *p, float frame_room,
				     float frame_slow, float fault_room,
				     float fault_slow)
{
	*p = (struct Ps2Pressure){ 0 };
	p->frame_room_ms = frame_room;
	p->frame_slow_ms = frame_slow;
	p->fault_room_ms = fault_room;
	p->fault_slow_ms = fault_slow;
}

/* 0 at or under room, 1 at or over slow, linear between. */
static inline float ps2_ramp(float v, float room, float slow)
{
	if (!(v > room))
		return 0.0f;
	if (v >= slow || slow <= room)
		return 1.0f;
	return (v - room) / (slow - room);
}

/*
 * A frame starts at now_ms. have_faults says the pager is there, and
 * fault_ms is its data-fault time so far.
 */
static inline void ps2_pressure_frame(struct Ps2Pressure *p, uint64_t now_ms,
				      int have_faults, uint32_t fault_ms)
{
	if (p->last_ms && now_ms >= p->last_ms) {
		float dt = (float)(now_ms - p->last_ms);

		dt = dt > 2000.0f ? 2000.0f : dt;
		p->frame_ms =
			p->frame_ms > 0.0f ?
				p->frame_ms + (dt - p->frame_ms) * 0.125f :
				dt;
	}
	p->last_ms = now_ms;
	if (have_faults) {
		if (!p->win_at || now_ms < p->win_at) {
			p->win_at = now_ms ? now_ms : 1;
			p->win_ms = fault_ms;
		} else if (now_ms - p->win_at >= 1000) {
			p->fault_rate =
				(float)(uint32_t)(fault_ms - p->win_ms) *
				1000.0f / (float)(now_ms - p->win_at);
			p->have_rate = 1;
			p->win_at = now_ms;
			p->win_ms = fault_ms;
		}
	}
	float a = ps2_ramp(p->frame_ms, p->frame_room_ms, p->frame_slow_ms);
	float b = p->have_rate ? ps2_ramp(p->fault_rate, p->fault_room_ms,
					  p->fault_slow_ms) :
				 0.0f;
	p->level = a > b ? a : b;
	p->alert = p->frame_ms >= p->frame_slow_ms ||
		   (p->have_rate && p->fault_rate >= p->fault_slow_ms);
}

/*
 * Effect density by load.
 *
 * The PC has its own density control: Config 59's factor, which scales the
 * generators' spawn counts and intervals and some particle counts. The PS2
 * has none; it sheds whole effects under load. Here the factor follows the
 * pressure: the game's own with none, down to fxmin at full.
 *
 * fxmin's floor: at 0 three draw paths draw nothing and the generators'
 * interval countdown stops, which is effects off, beyond the PS2.
 */
#define PS2_FX_MIN_FLOOR 0.05f

static inline float ps2_fx_factor(float level, float fxmin)
{
	fxmin = fxmin < PS2_FX_MIN_FLOOR ? PS2_FX_MIN_FLOOR :
		fxmin > 1.0f		 ? 1.0f :
					   fxmin;
	level = level < 0.0f ? 0.0f : level > 1.0f ? 1.0f : level;
	return 1.0f - level * (1.0f - fxmin);
}

/*
 * The PS2's "magic skip".
 *
 * The PS2's XiControlActor::UseMagic, under mem_alert or average_neck >= 9,
 * refuses an action as its own refusal does: no effect loaded or run, the
 * status deleted, its battle messages still put. It spares weapon skills,
 * the player's own actions, and actions that target the player. The PC's
 * UseMagic has the same refusal but no skip; the hook makes its test fail
 * under the same conditions. The PC's tech path (kinds 3, 0xe, 0xf) runs.
 * Every other kind that reaches UseMagic is skipped alike, as on the PS2:
 * others' abilities, item uses, ranged attacks and mob TP moves.
 */
enum {
	PS2_MAGIC_SKIP, /* no effect loaded or run; messages still put */
	PS2_MAGIC_CALM, /* no alert */
	PS2_MAGIC_UNKNOWN, /* no player id, or the status has no result */
	PS2_MAGIC_CASTER, /* the player casts */
	PS2_MAGIC_TARGET, /* the player is a target */
	PS2_MAGIC_TECH, /* kinds 3, 0xe, 0xf: the tech path, as the PS2 */
	PS2_MAGIC_REASONS
};

#define PS2_MAGIC_TARGETS 64

struct Ps2MagicIn {
	int alert; /* the pressure's */
	uint32_t player_id; /* the player's server id (0: not known) */
	int caster_is_player; /* `this` is the control actor */
	int have_result; /* the status has its result block (+0xc) */
	uint32_t caster_id; /* the result block's caster id (+8) */
	uint32_t kind; /* the result block's kind (+0xc) */
	int targets; /* the target ids read (at most PS2_MAGIC_TARGETS) */
	/* Each target entry's id (+4 of the 0x34-byte entries). */
	uint32_t target_id[PS2_MAGIC_TARGETS];
};

static inline int ps2_magic_decide(const struct Ps2MagicIn *in)
{
	if (!in->alert)
		return PS2_MAGIC_CALM;
	if (!in->player_id || !in->have_result)
		return PS2_MAGIC_UNKNOWN;
	if (in->caster_is_player || in->caster_id == in->player_id)
		return PS2_MAGIC_CASTER;
	for (int i = 0; i < in->targets && i < PS2_MAGIC_TARGETS; ++i)
		if (in->target_id[i] == in->player_id)
			return PS2_MAGIC_TARGET;
	if (in->kind == 3 || in->kind == 0xe || in->kind == 0xf)
		return PS2_MAGIC_TECH;
	return PS2_MAGIC_SKIP;
}

static inline const char *ps2_magic_reason(int r)
{
	static const char *const N[PS2_MAGIC_REASONS] = { "skipped", "calm",
							  "unknown", "caster",
							  "target",  "tech" };
	return r >= 0 && r < PS2_MAGIC_REASONS ? N[r] : "?";
}

/*
 * Effects in a fixed budget.
 *
 * The PS2 makes its effects' elements in their own heap and makes none
 * when it is full. This client allocates them from the second heap and
 * falls back to the Data heap, then ends the game when that fails too.
 * ElemGenerate cannot take a NULL element, so the fallback stays and the
 * spawn is what is refused. Once an element lands outside the effects'
 * heap the budget is full. Spawns of repeating generators (the generators'
 * idle loops, footsteps) are then refused, as Config 59 already thins
 * them, until a probe spawn lands in the effects' heap again. One-shot
 * generators are never refused.
 */
struct Ps2FxBudget {
	uint32_t probe_ms; /* setting: probe spawn interval when full (500) */
	int full; /* an element fell back, and no probe has landed since */
	uint64_t probe_at; /* when full: the next probe's time */
};

/* An element was allocated, in the effects' heap or not. */
static inline void ps2_fxbudget_alloc(struct Ps2FxBudget *b, int in_heap,
				      uint64_t now_ms)
{
	if (in_heap) {
		b->full = 0;
	} else {
		if (!b->full)
			b->probe_at = now_ms + b->probe_ms;
		b->full = 1;
	}
}

/* A repeating generator's spawn: 1 lets it run, 0 refuses it. */
static inline int ps2_fxbudget_spawn(struct Ps2FxBudget *b, uint64_t now_ms)
{
	if (!b->full)
		return 1;
	if (now_ms >= b->probe_at) {
		b->probe_at = now_ms + b->probe_ms;
		return 1;
	}
	return 0;
}

/*
 * Time-sliced opens.
 *
 * The PS2 opens (parses) at most one loaded file a frame, unless 32 or more
 * tasks wait. This client's load task opens a file in the same frame its
 * read ends. The hook makes "read done" look like "still reading" once the
 * frame's budget is spent, so the task comes back next frame.
 *
 * The game starts no task while its counter is over 0x10, and the counter
 * drops only when a task ends. So at most 17 tasks live, and a deferred
 * one keeps its slot and buffer. Two rules on that cap replace the PS2's
 * "32 wait" rule.
 *
 * The gate opens up to the budget a frame. Past it a task waits, unless:
 *   hold     the hold after a zone-in is on (the zone and the player's own
 *            models load there);
 *   event    an event holds full effects;
 *   busy     the game's counter is at busy (16) or more: one more task and
 *            no new load starts;
 *   backlog  backlog (8) or more tasks waited the frame before;
 *   waited   it has waited max_wait_ms already;
 *   full     the wait table is full.
 *
 * Under the memory alert (the 2004 PS2 client's: no free block over 1 MB)
 * the PS2 lets one load run at a time. Here the gate is then on whatever the
 * budget, opens one a frame, and none of the first four rules apply.
 */
#define PS2_OPENS_WAITING 64

struct Ps2OpenWait {
	uint32_t task;
	uint64_t since_ms;
};

struct Ps2Opens {
	int budget; /* setting: opens a frame, 0 for no gate */
	uint32_t max_wait_ms; /* setting: the longest a task waits (1000) */
	/*
	 * Settings, 0 for no rule: no gate once backlog waited last frame
	 * (8), or while the game's counter is at busy or more (16).
	 */
	int backlog;
	int busy;
	int opened; /* this frame */
	int waited, waited_last; /* tasks told to wait, this and last frame */
	struct Ps2OpenWait w[PS2_OPENS_WAITING];
	/* For the log: the longest wait let through, and waits begun. */
	uint32_t longest_ms;
	uint32_t tasks;
};

enum {
	PS2_OPEN_NOW, /* within the budget */
	PS2_OPEN_WAIT, /* deferred to the next frame */
	PS2_OPEN_OFF, /* no gate */
	PS2_OPEN_HOLD, /* the hold after a zone-in */
	PS2_OPEN_EVENT, /* an event holds full effects */
	PS2_OPEN_BUSY, /* the game's own cap is near */
	PS2_OPEN_BACKLOG, /* backlog or more waited last frame */
	PS2_OPEN_WAITED, /* waited max_wait_ms */
	PS2_OPEN_FULL, /* the wait table is full */
	PS2_OPEN_REASONS
};

static inline void ps2_opens_frame(struct Ps2Opens *o)
{
	o->waited_last = o->waited;
	o->waited = 0;
	o->opened = 0;
}

static inline void ps2_opens_forget(struct Ps2Opens *o, uint32_t task,
				    uint64_t now_ms)
{
	for (int i = 0; i < PS2_OPENS_WAITING; ++i)
		if (o->w[i].task == task) {
			uint64_t d = now_ms - o->w[i].since_ms;

			if (d > o->longest_ms)
				o->longest_ms = (uint32_t)d;
			o->w[i].task = 0;
		}
}

/*
 * What the gate is told besides the task: the hold, an event, the game's
 * task counter (-1 when not known) and the memory alert.
 */
struct Ps2OpenIn {
	int hold, event, in_flight, alert;
};

/*
 * A task found its read done. Returns PS2_OPEN_WAIT to defer it, else the
 * reason it opens now.
 */
static inline int ps2_opens_allow(struct Ps2Opens *o, uint32_t task,
				  uint64_t now_ms, const struct Ps2OpenIn *in)
{
	int r, budget = in->alert ? 1 : o->budget;

	if (budget <= 0)
		r = PS2_OPEN_OFF;
	else if (!in->alert && in->hold)
		r = PS2_OPEN_HOLD;
	else if (!in->alert && in->event)
		r = PS2_OPEN_EVENT;
	else if (!in->alert && o->busy > 0 && in->in_flight >= o->busy)
		r = PS2_OPEN_BUSY;
	else if (!in->alert && o->backlog > 0 && o->waited_last >= o->backlog)
		r = PS2_OPEN_BACKLOG;
	else if (o->opened < budget)
		r = PS2_OPEN_NOW;
	else {
		int at = -1, free_ = -1;

		for (int i = 0; i < PS2_OPENS_WAITING; ++i) {
			if (o->w[i].task == task)
				at = i;
			/*
			 * An entry left by a task that went away without
			 * opening is free after 10 waits' time.
			 */
			if (free_ < 0 &&
			    (!o->w[i].task ||
			     now_ms - o->w[i].since_ms >
				     10ull * o->max_wait_ms + 1000u))
				free_ = i;
		}
		if (at < 0 && free_ < 0)
			r = PS2_OPEN_FULL;
		else if (at >= 0 &&
			 now_ms - o->w[at].since_ms >= o->max_wait_ms)
			r = PS2_OPEN_WAITED;
		else {
			if (at < 0) {
				o->w[free_].task = task;
				o->w[free_].since_ms = now_ms;
				o->tasks++;
			}
			o->waited++;
			return PS2_OPEN_WAIT;
		}
	}
	o->opened++;
	ps2_opens_forget(o, task, now_ms);
	return r;
}

static inline const char *ps2_open_reason(int r)
{
	static const char *const N[PS2_OPEN_REASONS] = {
		"now",	"wait",	   "off",    "hold", "event",
		"busy", "backlog", "waited", "full"
	};
	return r >= 0 && r < PS2_OPEN_REASONS ? N[r] : "?";
}
