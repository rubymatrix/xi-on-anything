/*
 * A run's log and result files over one TCP connection to
 * tools/wii_net_run.py, so a Wii with no cable to a computer can be run,
 * watched and collected without moving the SD card.
 *
 * The connection opens with a "HELLO WLNET2 <run name>" line. After it,
 * everything goes as checksummed records (net_ring.h) holding:
 *   - log lines (a line that starts with HELLO, FILE, END or QUIT gets a
 *     space first),
 *   - "FILE <name> <size>" followed by the file's bytes,
 *   - "END" when the program leaves.
 * The PC may send "QUIT", which ends the program and returns to the
 * Homebrew Channel, ready for the next wiiload.
 *
 * It never stalls the program. Lines go in a ring that the stream's own thread
 * empties into a non-blocking socket. A full ring drops the new line and
 * counts it. Every network call is made on that thread, because IOS fails
 * concurrent blocking calls on one socket.
 */
#pragma once

#include <stdint.h>

/*
 * spec is "listen:<port>" (the PC connects, which gets through WSL2's NAT) or
 * "<host>:<port>" (the program connects). Returns 1 if the thread started.
 */
int xi_net_stream_open(const char *spec, const char *run_name);
int xi_net_stream_active(void);

/*
 * One log line, without its newline. Safe from any thread; never blocks on the
 * network.
 */
void xi_net_stream_line(const char *text);
/*
 * Free bytes in the ring, 0 with no stream. A caller sending many lines waits
 * for room so they are not dropped.
 */
uint32_t xi_net_stream_room(void);

/*
 * Queues a file to send after the lines queued before it. The file is read
 * when its turn comes.
 */
int xi_net_stream_send_file(const char *path, const char *name);

/* Sends what is queued, then END, waits at most flush_ms, and closes. */
void xi_net_stream_close(uint32_t flush_ms);

/*
 * For the launcher (XI_LAUNCHER_APP). Like xi_net_stream_close but without
 * END, so the PC waits for the game the launcher starts to carry on the run.
 */
void xi_net_stream_handoff(uint32_t flush_ms);

/*
 * Set when the PC sent QUIT. The stream then calls the handler, or exit(0)
 * when none is set.
 */
int xi_net_stream_quit_requested(void);
void xi_net_stream_set_quit(void (*fn)(void));

struct XiNetStreamStats {
	uint32_t connects, lines_sent, lines_dropped, files_sent, files_dropped,
		bytes_sent;
	/*
	 * Ring bytes and files that failed connections left for the next one.
	 * Both stay 0 with FFXI_WII_STREAMOLD=1, which drops them instead.
	 * files_dropped counts files given up: the queue was full, or the send
	 * failed XI_NET_FILE_TRIES times.
	 */
	uint32_t bytes_kept, files_resent;
};
void xi_net_stream_stats(struct XiNetStreamStats *s);
/*
 * The last failed step and its IOS result, for the log on the SD card:
 * "connect gave -26 (3 failures)".
 */
const char *xi_net_stream_why(void);

/*
 * Brings the network up: 0, or IOS's error after timeout_ms. Does not use
 * libogc's net_init (net_stream.c says why). Safe from any thread.
 */
int xi_wii_net_up(uint32_t timeout_ms);
