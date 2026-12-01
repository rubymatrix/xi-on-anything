/*
 * The packet runtime's ways: how a zone submesh draw finds its Z4 record from
 * the game's own model, without hashing per draw. Shared by d3d8.c, the host
 * and the back end, so it holds no device code.
 * - struct ZpTab: records named by (slot, generation) handles. Generations
 *   come from one counter, so a reused slot never matches an old handle.
 * - struct ZpWay: one submesh's binding under a tag (the draw's values, the
 *   read set, the texture and buffer handles, the count), the record's handle
 *   and each stage's texture generation.
 * - struct ZpModel: the game's model with a pair of ways per submesh. Models
 *   are capped by bytes, least recently drawn first out, and freed two frames
 *   later since a parked guest thread may still hold one.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* --- the handle table */
enum {
	/*
	 * (Z4's 512 KB cap holds some 400 raw records or 800 level-1 ones; slot
	 * 0 is never given out)
	 */
	ZP_SLOTS = 2048
};

struct ZpHandle {
	uint32_t gen;
	uint32_t slot; /* 0: none */
};

struct ZpTab {
	void *p[ZP_SLOTS];
	uint32_t gen[ZP_SLOTS];
	uint16_t freel[ZP_SLOTS];
	uint32_t nfree, top, counter, live, peak;
	/* slots given out, given back, asks refused (no slot free) */
	uint64_t made, released, full;
};

static inline void zp_tab_init(struct ZpTab *t)
{
	memset(t, 0, sizeof(*t));
}

/*
 * the slot of the record p: *slot_io when it has one, else a new one (0: the
 * table is full, counted)
 */
static inline uint32_t zp_ref(struct ZpTab *t, uint16_t *slot_io, void *p)
{
	if (*slot_io)
		return *slot_io;
	uint32_t s;

	if (t->nfree)
		s = t->freel[--t->nfree];
	else if (t->top + 1 < ZP_SLOTS)
		s = ++t->top;
	else
		return t->full++, 0;
	t->p[s] = p;
	t->gen[s] = ++t->counter;
	if (!t->counter)
		/* (the counter's wrap: 0 is never a generation) */
		t->gen[s] = t->counter = 1;
	*slot_io = (uint16_t)s;
	t->live++;
	t->made++;
	t->peak = t->live > t->peak ? t->live : t->peak;
	return s;
}

/*
 * the record's slot given back before its memory is freed: its generation moves
 * on, so every handle to it is stale
 */
static inline void zp_unref(struct ZpTab *t, uint32_t slot)
{
	if (!slot || slot >= ZP_SLOTS || !t->p[slot])
		return;
	t->p[slot] = NULL;
	t->gen[slot] = ++t->counter ? t->counter : (t->counter = 1);
	t->freel[t->nfree++] = (uint16_t)slot;
	t->live--;
	t->released++;
}

static inline struct ZpHandle zp_handle(const struct ZpTab *t, uint32_t slot)
{
	struct ZpHandle h = { slot && slot < ZP_SLOTS ? t->gen[slot] : 0,
			      slot };
	return h;
}

/* the record a handle names, NULL when it was given back (or never was) */
static inline void *zp_get(const struct ZpTab *t, uint32_t slot, uint32_t gen)
{
	return slot && slot < ZP_SLOTS && t->gen[slot] == gen ? t->p[slot] :
								NULL;
}

/*
 * the frame a list given up waits for before it is freed: the frame that last
 * called it (its stamp), and at the latest the frame current when it is given
 * up. A runtime that CALLs a list without stamping it (the stamp 0, or an old
 * frame) cannot leave GX reading freed memory: the list is freed once GX has
 * retired that frame
 */
static inline uint32_t zp_list_retire_frame(uint32_t stamp, uint32_t now)
{
	return stamp < now ? now : stamp;
}

/* --- ways */
struct ZpWay {
	/* V: the fields the body sets by value (d3d8.c's zp_vword) */
	uint32_t v0, v1;
	/*
	 * the draw's stage-0 texture and vertex buffer, as the game names them
	 * (COM pointers)
	 */
	uint32_t tex0, vb;
	uint32_t count; /* the primitives */
	uint32_t rgen; /* the record's handle: its generation, */
	uint16_t slot; /* its slot (0: nothing bound) */
	uint16_t rset; /* the read set's id */
	/*
	 * the stages' texture generations (the stages below the draw's stage
	 * count; 0 for no texture)
	 */
	uint32_t tg[4];
};

_Static_assert(sizeof(struct ZpWay) == 44, "ZpWay: 44 bytes (C6)");

struct ZpModel {
	struct ZpModel *next, *lru_prev, *lru_next;
	uint32_t model, groups, ngroups, nsub, cap_sub, frame, epoch, bytes;
	/*
	 * then nsub x 2 ways and nsub bytes (the way last hit or bound of each
	 * pair)
	 */
	struct ZpWay way[];
};

static inline struct ZpWay *zp_pair(struct ZpModel *m, uint32_t k)
{
	return &m->way[2 * k];
}
static inline uint8_t *zp_mru(struct ZpModel *m, uint32_t k)
{
	return (uint8_t *)&m->way[2 * m->cap_sub] + k;
}

enum { ZP_BUCKETS = 1024 };

struct ZpModels {
	struct ZpModel *bucket[ZP_BUCKETS];
	struct ZpModel *lru_head, *lru_tail; /* head: the most recently drawn */
	/*
	 * given up: freed two frames on (the next link is struct ZpModel.next)
	 */
	struct ZpModel *retire;
	uint32_t bytes, cap, count, frame, epoch;
	uint64_t made, remade, evicted, refused_cap, refused_floor,
		refused_nomem, flushed;
};

static inline uint32_t zp_model_bytes(uint32_t nsub)
{
	return (uint32_t)sizeof(struct ZpModel) +
	       nsub * 2u * (uint32_t)sizeof(struct ZpWay) + ((nsub + 3u) & ~3u);
}

static inline void zp_models_init(struct ZpModels *t, uint32_t cap_bytes)
{
	memset(t, 0, sizeof(*t));
	t->cap = cap_bytes;
	t->frame = 1;
	t->epoch = 1;
}

static inline uint32_t zp_model_hash(uint32_t model)
{
	return ((model >> 3) * 2654435761u) >> 22 & (ZP_BUCKETS - 1);
}

static inline void zp_models_unlink(struct ZpModels *t, struct ZpModel *m)
{
	if (m->lru_prev)
		m->lru_prev->lru_next = m->lru_next;
	else
		t->lru_head = m->lru_next;
	if (m->lru_next)
		m->lru_next->lru_prev = m->lru_prev;
	else
		t->lru_tail = m->lru_prev;
	m->lru_prev = m->lru_next = NULL;
}

static inline void zp_models_front(struct ZpModels *t, struct ZpModel *m)
{
	m->lru_prev = NULL;
	m->lru_next = t->lru_head;
	if (t->lru_head)
		t->lru_head->lru_prev = m;
	t->lru_head = m;
	if (!t->lru_tail)
		t->lru_tail = m;
}

/*
 * a model out of the table, its memory freed two frames on (m->frame is reused
 * as the frame it was given up)
 */
static inline void zp_models_drop(struct ZpModels *t, struct ZpModel *m)
{
	struct ZpModel **pp = &t->bucket[zp_model_hash(m->model)];

	while (*pp && *pp != m)
		pp = &(*pp)->next;
	if (*pp)
		*pp = m->next;
	zp_models_unlink(t, m);
	t->bytes -= m->bytes;
	t->count--;
	m->frame = t->frame;
	m->next = t->retire;
	t->retire = m;
}

/* at each frame: the models given up two frames ago freed */
static inline void zp_models_frame(struct ZpModels *t)
{
	t->frame++;
	for (struct ZpModel **pp = &t->retire; *pp;) {
		struct ZpModel *m = *pp;

		if (m->frame + 2 <= t->frame)
			*pp = m->next, free(m);
		else
			pp = &m->next;
	}
}

/* every model given up (a switch, a flush of the read set's ids) */
static inline void zp_models_flush(struct ZpModels *t)
{
	while (t->lru_head)
		zp_models_drop(t, t->lru_head);
	t->flushed++;
}

/*
 * the model's record when there is one for these (the same groups and count:
 * else the guest's model moved, and it is made again), made the most recent
 * once a frame
 */
static inline struct ZpModel *zp_model_find(struct ZpModels *t, uint32_t model,
					    uint32_t groups, uint32_t ngroups)
{
	for (struct ZpModel *m = t->bucket[zp_model_hash(model)]; m;
	     m = m->next)
		if (m->model == model) {
			if (m->groups != groups || m->ngroups != ngroups)
				return NULL;
			if (m->frame != t->frame) {
				m->frame = t->frame;
				if (t->lru_head != m)
					zp_models_unlink(t, m),
						zp_models_front(t, m);
			}
			return m;
		}
	return NULL;
}

/*
 * a record for the model (the old one of its address, if any, given up): NULL
 * when the cap is reached with every model in use, when the floor says so
 * (`low`: MEM2 under it) or memory is short; counted
 */
static inline struct ZpModel *zp_model_make(struct ZpModels *t, uint32_t model,
					    uint32_t groups, uint32_t ngroups,
					    uint32_t nsub, int low)
{
	struct ZpModel *old = NULL;

	for (struct ZpModel *m = t->bucket[zp_model_hash(model)]; m;
	     m = m->next)
		if (m->model == model)
			old = m;
	const uint32_t bytes = zp_model_bytes(nsub);

	if (old) {
		if (old->cap_sub >= nsub) {
			/*
			 * (made again in place: the ways emptied, so that no
			 * pointer a parked thread holds goes stale)
			 */
			old->groups = groups, old->ngroups = ngroups,
			old->nsub = nsub, old->frame = t->frame,
			old->epoch = t->epoch;
			memset(&old->way[0], 0,
			       (size_t)old->cap_sub * 2u *
					       sizeof(struct ZpWay) +
				       (size_t)((old->cap_sub + 3u) & ~3u));
			if (t->lru_head != old)
				zp_models_unlink(t, old),
					zp_models_front(t, old);
			return t->remade++, old;
		}
		zp_models_drop(t, old);
	}
	if (low)
		return t->refused_floor++, (struct ZpModel *)NULL;
	while (t->bytes + bytes > t->cap && t->lru_tail &&
	       t->lru_tail->frame + 1 < t->frame)
		zp_models_drop(t, t->lru_tail), t->evicted++;
	if (t->bytes + bytes > t->cap)
		return t->refused_cap++, (struct ZpModel *)NULL;
	struct ZpModel *m = (struct ZpModel *)calloc(1, bytes);

	if (!m)
		return t->refused_nomem++, (struct ZpModel *)NULL;
	m->model = model, m->groups = groups, m->ngroups = ngroups,
	m->nsub = m->cap_sub = nsub, m->frame = t->frame, m->epoch = t->epoch;
	m->bytes = bytes;
	m->next = t->bucket[zp_model_hash(model)];
	t->bucket[zp_model_hash(model)] = m;
	zp_models_front(t, m);
	t->bytes += bytes;
	t->count++;
	t->made++;
	return m;
}

/*
 * the body counted another number of submeshes than the record holds, its
 * groups array and their count the same (a group's count moved: another model
 * at the address, a zone change): the record is not found again, and its next
 * instance makes it again (in place when it has room), with the ways for the
 * new count; else the submeshes past the old count were refused for as long as
 * the record lived, drawn every frame
 */
static inline void zp_model_forget(struct ZpModel *m)
{
	m->groups = 0;
	m->ngroups = 0;
}

/*
 * a model whose ways were made under an older epoch of the read set's ids (the
 * ids wrapped): the ways emptied
 */
static inline void zp_model_reset(struct ZpModels *t, struct ZpModel *m)
{
	memset(&m->way[0], 0,
	       (size_t)m->cap_sub * 2u * sizeof(struct ZpWay) +
		       (size_t)((m->cap_sub + 3u) & ~3u));
	m->epoch = t->epoch;
}
