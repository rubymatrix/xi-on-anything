/*
 * Frame pacing against the display (pace.c).
 *
 * With vsync, a frame stays on the display for a whole number of
 * refreshes. If the world moves by the same step every frame while frames
 * stay up for one refresh or two, things move unevenly on screen. pace.c
 * aims each frame at a refresh and steps the world by the time between
 * aims, so every frame shows the world as of the moment it goes up.
 *
 * It needs two things of the back end: to say when frames went up (gfx.h's
 * gfx_shown_report), and to hold a finished frame until its refresh
 * (gfx_present_at_ns). Without them it never aims, and frame.c keeps its
 * own steady step. The same goes while every frame waits for the display
 * (the machine is faster than the refresh rate from the start): the
 * display's queue then paces the frames evenly by itself.
 *
 * frame.c calls it on the game's thread: pace_shown for each report,
 * pace_begin at the top of a frame, pace_present before the frame goes to
 * the back end. It reads no clock and uses no runtime, so
 * tests/host/pace_test.c runs it against a made-up display.
 */
#pragma once

#include <stdint.h>

/* A frame aimed at a refresh (pace_begin). */
struct pace_frame {
	double dt; /* the world's step, sixtieths of a second */
	unsigned int step; /* the refreshes the step spans */
	uint64_t aim_ns; /* when the frame should go up */
	uint64_t start_ns; /* begin its work no sooner than this; 0: at once */
};

/* How to hand a frame to the back end (pace_present). */
struct pace_present {
	uint32_t tag; /* gfx_present_tag for this frame */
	uint64_t at_ns; /* gfx_present_at_ns for this frame */
};

/* Where an aimed frame went up (pace_shown). */
struct pace_landed {
	unsigned int ago; /* presents since that frame; 0 is the last */
	int off; /* refreshes after its aim; negative is before */
};

/* Why frames are aimed or not (pace_state). */
enum pace_state {
	PACE_OFF, /* pace_enable(0) */
	PACE_NO_REPORTS, /* the back end does not say when frames go up */
	PACE_NO_HOLD, /* it cannot hold a frame until its refresh */
	PACE_NO_CLOCK, /* frames do not go up on a steady refresh */
	PACE_NO_LEAD, /* every frame waits for the display, which paces them */
	PACE_PAUSED, /* too many frames went up off their aim */
	PACE_IDLE, /* ready, and no frame was begun */
	PACE_FOLLOWING, /* frames are aimed */
};

/* Totals since pace_reset, for the log and the trace. */
struct pace_stats {
	double hz; /* the display's measured refresh rate, 0 unknown */
	double lead_ms; /* from handing a frame over to it going up */
	uint32_t aimed; /* frames aimed at a refresh */
	uint32_t on_aim, early, late; /* where their reports say they went */
	uint32_t slow; /* aimed frames whose work ran past their refresh */
};

/* Forgets the display's clock and every frame sent. */
void pace_reset(void);
/* Aiming on or off. Off, pace_begin always returns 0. */
void pace_enable(int on);
/*
 * The display's refresh rate (0 unknown), and whether the back end holds a
 * frame until gfx_present_at_ns without making the caller wait.
 */
void pace_display(double hz, int can_hold);
/*
 * A frame went up: its tag, when the back end handed it to the system,
 * how long it waited for a window image before that, and when the display
 * showed it. now is the caller's clock. Returns 1 and fills landed when the
 * frame was aimed.
 */
int pace_shown(uint32_t tag, uint64_t called_ns, uint64_t wait_ns,
	       uint64_t shown_ns, uint64_t now, struct pace_landed *landed);
/*
 * The top of a frame. cap is the frame rate to keep, 0 for none. usual_dt
 * is the step the caller would take, in sixtieths. Returns 1 and fills f
 * when the frame is aimed at a refresh. The caller then waits until
 * f->start_ns before the frame's work. Returns 0 while the display cannot
 * be followed: the caller steps as it always has.
 */
int pace_begin(uint64_t now, uint32_t cap, double usual_dt,
	       struct pace_frame *f);
/*
 * The frame is about to go to the back end. Call it for every present,
 * aimed or not. done is when the frame's work ended. now is after any wait
 * of the caller's own.
 */
void pace_present(uint64_t done, uint64_t now, struct pace_present *p);
/* 1 when this back end says when frames go up and can hold one. */
int pace_able(void);
enum pace_state pace_state(uint64_t now);
/* The display's measured refresh rate, 0 while it is not known. */
double pace_hz(uint64_t now);
void pace_stats(struct pace_stats *s);
