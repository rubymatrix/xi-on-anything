/*
 * The Wii's audio output ring (sdl_wii.c): AIR_N blocks and a mute block
 * between the mixer's thread and the audio interface's DMA interrupt. Only
 * the decisions live here, no hardware and no thread: sdl_wii.c programs
 * what they say, and a test can drive them with a fake DMA.
 *
 * The interface plays a block from the start address and length its
 * registers hold. When that block begins it interrupts, and what the
 * callback programs then is the block that starts at the next interrupt
 * (left alone, the same block plays again). So a block is the hardware's
 * for two ticks: latched, then playing. The callback is the clock: every
 * tick it latches a mixed block when one is ready, else the mute block.
 * A mute block after the first mixed one is an underrun, and that tick's
 * frames are owed to the cursors, which the mixer walks before its next
 * block. The callback never waits.
 *
 * The slots are a FIFO of two counters with one writer each: head is the
 * mixer's (blocks mixed), tail the callback's (blocks latched). Slot i is
 * counter % AIR_N. The mixer may fill slot head only while
 * head - tail <= AIR_N - 3: the two the hardware holds are tail - 1 and
 * tail - 2, and are never written. So at most AIR_N - 2 are ready: with
 * AIR_N 6, four, or 40 ms at 10 ms a block, which is how long the mixer may
 * be kept from running without a mute block. The latency is 50 to 60 ms.
 */
#ifndef AI_RING_H
#define AI_RING_H

#include <stdint.h>

/* The ring's blocks, besides the mute block. */
#define AIR_N 6u
/* "The mute block". */
#define AIR_MUTE (-1)

struct AiRing {
	/* The mixer's: blocks mixed and ready. */
	uint32_t head;
	/*
	 * The callback's: blocks latched, interrupts, and mute blocks
	 * latched after the first mixed one (underruns).
	 */
	uint32_t tail, ticks, mutes;
	/* The callback's: what the hardware holds, a slot or AIR_MUTE. */
	int latched, playing;
	/* The callback's: a mixed block was latched once. */
	int primed;
	/* The mixer's: mutes already walked. */
	uint32_t mutes_seen;
};

static inline uint32_t air_load(const uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void air_store(uint32_t *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static inline void air_init(struct AiRing *r)
{
	r->head = r->tail = 0;
	/* The start programs the mute block. */
	r->latched = r->playing = AIR_MUTE;
	r->ticks = r->mutes = r->mutes_seen = 0;
	r->primed = 0;
}

/* The DMA interrupt: the latched block begins. Returns what to latch next. */
static inline int air_tick(struct AiRing *r)
{
	uint32_t t = r->tail;
	int next;

	air_store(&r->ticks, r->ticks + 1);
	r->playing = r->latched;
	if (t != air_load(&r->head)) {
		next = (int)(t % AIR_N);
		r->primed = 1;
		air_store(&r->tail, t + 1);
	} else {
		next = AIR_MUTE;
		if (r->primed)
			air_store(&r->mutes, r->mutes + 1);
	}
	r->latched = next;
	return next;
}

/* The mixer: the slot to fill next, or -1 while the ring is full. */
static inline int air_take(const struct AiRing *r)
{
	uint32_t h = r->head, t = air_load(&r->tail);

	return h - t <= AIR_N - 3u ? (int)(h % AIR_N) : -1;
}

/* The mixer: the slot air_take gave is filled and flushed. */
static inline void air_ready(struct AiRing *r)
{
	air_store(&r->head, r->head + 1);
}

/* The mixer: underruns since it last asked, each a block's frames owed. */
static inline uint32_t air_owed(struct AiRing *r)
{
	uint32_t m = air_load(&r->mutes), n = m - r->mutes_seen;

	r->mutes_seen = m;
	return n;
}

#endif
