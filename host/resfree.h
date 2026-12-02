/*
 * Free a resource at its last release. The decisions live here, apart from
 * guest memory, so tests/wii/resfree_test.c can run them against a model of
 * the game's resource forest.
 *
 * The PS2's SubRef frees a file when its count reaches 0. The PC's SubRef
 * only counts down. A hook at its exit notes a root that reached 0. At the
 * next frame each noted handle is looked at again. The game's own
 * destroy-if-unreferenced runs only if all of this still holds: the handle
 * names the same resource, it is a root, its count word is 0 (bit 15 clear,
 * so not loading), it is not locked, and it has been at 0 for the grace. An
 * AddRef in between drops it from the queue.
 */
#ifndef RESFREE_H
#define RESFREE_H

#include <stdint.h>
#include <string.h>

#define RF_QUEUE 512

enum {
	RF_FREED, /* destroyed, and gone */
	RF_REFUSED, /* the game's destroy ran and kept the resource */
	RF_REVIVED, /* its count is above 0 again */
	RF_LOCKED, /* the lock bit (+0x1a bit 2) is set */
	RF_LOADING, /* bit 15 of the count word: a file in load */
	RF_STALE, /* the handle names another resource, or none */
	RF_NOTROOT, /* a parent was set since: only roots are destroyed */
	RF_BUSY, /* kept for later: loads in flight (FFXI_PS2_RESFREE_BUSY) */
	RF_CALM, /* kept for later: no memory alert (FFXI_PS2_RESFREE=alert) */
	RF_REASONS
};

struct RfFacts {
	int valid; /* the handle is in the pool and names `res` */
	int root; /* the resource is its own root */
	uint16_t word; /* the count word, +0x18 */
	uint8_t lock; /* +0x1a */
};

struct RfOps {
	void *ctx;
	/* Returns 0 when unreadable, taken as stale. */
	int (*facts)(void *ctx, uint32_t handle, uint32_t res,
		     struct RfFacts *out);
	/* The game's destroy-if-unreferenced. */
	void (*destroy)(void *ctx, uint32_t handle);
	int busy; /* loads in flight, 0 when not asked */
	int calm; /* destroy nothing yet: the memory alert is down */
};

struct Rf {
	struct {
		uint32_t handle, res;
		uint64_t ms;
	} q[RF_QUEUE];
	int n;
	uint32_t grace_ms;
	uint32_t noted, full; /* handles noted; those the full queue lost */
	uint32_t by[RF_REASONS]; /* decisions, since the start */
	uint32_t kept_grace; /* looks that kept an entry for its grace */
	uint32_t most; /* the queue's longest */
};

static inline void rf_init(struct Rf *r, uint32_t grace_ms)
{
	memset(r, 0, sizeof(*r));
	r->grace_ms = grace_ms;
}

/*
 * At SubRef's exit: handle names res, a root whose count is 0. A handle
 * already queued gets the new time.
 */
static inline void rf_note(struct Rf *r, uint32_t handle, uint32_t res,
			   uint64_t now)
{
	for (int i = 0; i < r->n; ++i)
		if (r->q[i].handle == handle) {
			r->q[i].res = res;
			r->q[i].ms = now;
			return;
		}
	if (r->n >= RF_QUEUE) {
		++r->full;
		return;
	}
	r->q[r->n].handle = handle;
	r->q[r->n].res = res;
	r->q[r->n].ms = now;
	++r->n;
	++r->noted;
	if ((uint32_t)r->n > r->most)
		r->most = (uint32_t)r->n;
}

/*
 * Each frame: decide every noted handle. Entries kept for later (grace not
 * passed, loads in flight) stay in order.
 */
static inline void rf_frame(struct Rf *r, uint64_t now, const struct RfOps *o)
{
	int keep = 0, n = r->n;

	for (int i = 0; i < n; ++i) {
		uint32_t h = r->q[i].handle, res = r->q[i].res;
		uint64_t ms = r->q[i].ms;
		struct RfFacts f;
		int why;

		if (!o->facts(o->ctx, h, res, &f) || !f.valid)
			why = RF_STALE;
		else if (!f.root)
			why = RF_NOTROOT;
		else if (f.word & 0x7fffu)
			why = RF_REVIVED;
		else if (f.word & 0x8000u)
			why = RF_LOADING;
		else if (f.lock & 4u)
			why = RF_LOCKED;
		else if (now - ms < r->grace_ms) {
			++r->kept_grace;
			r->q[keep++] = r->q[i];
			continue;
		} else if (o->busy) {
			++r->by[RF_BUSY];
			r->q[keep++] = r->q[i];
			continue;
		} else if (o->calm) {
			++r->by[RF_CALM];
			r->q[keep++] = r->q[i];
			continue;
		} else {
			o->destroy(o->ctx, h);
			struct RfFacts g;

			why = o->facts(o->ctx, h, res, &g) && g.valid ?
				      RF_REFUSED :
				      RF_FREED;
		}
		++r->by[why];
	}
	/* Entries the destroys noted themselves sit after n. Keep them. */
	for (int i = n; i < r->n; ++i)
		r->q[keep++] = r->q[i];
	r->n = keep;
}

static inline const char *rf_reason(int why)
{
	static const char *const N[RF_REASONS] = {
		"freed", "refused",    "revived", "locked",  "loading",
		"stale", "not a root", "busy",	  "no alert"
	};
	return why >= 0 && why < RF_REASONS ? N[why] : "?";
}

#endif
