/*
 * Frame trace (frametrace.c): one CSV row per frame, for finding out why a
 * player sees stutter. It records where each frame's time went, what the
 * frame pacer (frame.c) handed the world, what the display showed, and how
 * far the player and camera moved. A summary goes to the log at the end.
 *
 * Start it with /frametrace in chat, or FFXI_FRAMETRACE=<seconds> to start
 * on first entering the world (FFXI_FRAMETRACE_GPU=1 to time the GPU's
 * passes too). Off, each call costs one branch.
 *
 * All calls come from the game's thread.
 */
#pragma once

#include <stdint.h>

/* frametrace_hook_end's flags: this frame's pacing state */
enum {
	FT_UNCAPPED = 1, /* the player's uncapped pacing (frame.c) */
	FT_MENUS30 = 2, /* out of the world, kept to the menus' 30 fps */
	FT_UNPACED = 4, /* the game's divisor is 0 */
	FT_ADDON = 8, /* an addon set the divisor (FastCS, the fps addon) */
	FT_BACKGROUND = 16, /* another app has the focus */
	FT_WORLD = 32, /* in the world, not the title or lobby */
};

/*
 * Reads FFXI_FRAMETRACE. Traces go in dir (the data folder), or the working
 * folder when dir is NULL.
 */
void frametrace_setup(const char *dir);
/*
 * Starts a trace of the next seconds (1 to 3600). With gpu, the GPU's passes
 * are timed too (gfx_pass_timing), at a small cost of their own. Returns 1,
 * or 0 when one is running or the file cannot be made.
 */
int frametrace_start(unsigned int seconds, int gpu);
/* Ends the trace early and logs its summary. */
void frametrace_stop(void);
int frametrace_active(void);
/* The current or last trace's file, "" before the first. */
const char *frametrace_path(void);

/* At the start and end of the host's Present hook. */
void frametrace_hook_begin(void);
void frametrace_hook_end(uint32_t divisor, uint32_t limit, unsigned int flags);
/* After the frame went to the back end (gfx_present returned). */
void frametrace_presented(void);

/*
 * From frame.c's pacer, in sixtieths of a second: the measured frame, the
 * median it smooths to, the delta handed out, the whole sixtieths, and
 * how far the world's clock is behind the wall clock.
 */
void frametrace_pace(double raw, double median, double dt, uint32_t whole,
		     double drift);
/*
 * From frame.c's frame limiter: the time it waited, how late it was
 * against its deadline (after its sleep when it slept, else on arrival;
 * negative is early), and whether it gave up and started its pace again.
 */
void frametrace_limiter(uint64_t wait_ns, int64_t late_ns, int reset);
/*
 * From frame.c's display pacing (pace.h), for this present: its number, and
 * for a frame aimed at a refresh the refreshes its step spans (0 when not
 * aimed), when it should go up, and the lead in use.
 */
void frametrace_aim(uint32_t tag, unsigned int step, uint64_t aim_ns,
		    double lead_ms);
/*
 * The frame waited wait_ns at its top, before its work, and woke late_ns
 * after it meant to. The wait counts as the limiter's, not the game's.
 */
void frametrace_idle(uint64_t wait_ns, int64_t late_ns);
/*
 * The frame presented as tag went up at shown_ns. For an aimed frame, off
 * is the refreshes after its aim (negative is before).
 */
void frametrace_landed(uint32_t tag, uint64_t shown_ns, int aimed, int off);
