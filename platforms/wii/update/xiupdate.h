/*
 * HorizonXI game updates, fetched and applied on the console itself.
 *
 * The update list comes from HorizonXI's launcher API (HTTPS, JSON). Each
 * update is a zip shared only by BitTorrent, as a magnet link. So a small
 * BitTorrent client of our own fetches it: peers from UDP and HTTP(S)
 * trackers, the info dictionary from the peers, every piece checked by
 * SHA-1, and resumable. The zip is then unpacked over the game folder (each
 * file written beside its place and renamed over it), the update's
 * deleteFiles removed, and the version file written last. An update cut
 * anywhere is taken up again by the next run.
 *
 * The zips hold HorizonXI's install root. Their "SquareEnix/FINAL FANTASY
 * XI/..." files go into the game folder (default sd:/xi/FINAL FANTASY XI).
 * The rest (Ashita, its addons, the Windows launcher) is left out and
 * counted in the log.
 *
 * The installed version is <game>/version.json, the PC launcher's own file
 * copied there ({"version":"2.0.5"}); <game>/../version.json is read too.
 * It is rewritten as {"version":"2.0.5","update":24}. Downloads and their
 * resume state live in <game>/../xi-update/.
 *
 * Portable C over BSD sockets, with HTTPS through mbedtls when the build
 * defines XI_UPDATE_TLS. All memory comes from the heap: a few MB at most
 * while downloading.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum XuPhase {
	XU_IDLE,
	XU_CHECK, /* reading the update list */
	XU_TRACKERS, /* asking the trackers for peers */
	XU_METADATA, /* the torrent's info dictionary from peers */
	XU_DOWNLOAD,
	XU_VERIFY, /* a resumed download's pieces checked again */
	XU_EXTRACT,
	XU_DELETE,
	XU_DONE, /* nothing (more) to do */
	XU_FAILED,
	XU_CANCELLED,
};

struct XuProgress {
	enum XuPhase phase;
	int pending; /* updates still to apply, after a check */
	/* 1-based: the update being applied, of the first pending count */
	int index;
	/* Update numbers (the API's "version"). installed -1: not known. */
	int installed, latest;
	char installed_name[16]; /* marketing versions ("2.0.2") */
	char latest_name[16];
	char file[64]; /* the update zip in hand */
	/* Verified bytes when downloading, written ones when extracting. */
	uint64_t done, total;
	uint64_t need_bytes; /* the pending downloads' size */
	uint64_t free_bytes; /* free space where the game is, 0: not known */
	uint32_t rate; /* bytes a second over the last few seconds */
	int peers, peers_known; /* connected peers, addresses known */
	int skipped; /* zip entries outside the game folder */
	char error[160]; /* why it failed */
};

struct XuOptions {
	const char *game_dir; /* default "sd:/xi/FINAL FANTASY XI" */
	const char *work_dir; /* default <game_dir>/../xi-update */
	/* Default HorizonXI's launcher API. FFXI_UPDATE_API overrides. */
	const char *api;
	int apply; /* 0: check only */
	int max_peers; /* default 8 */
	int only; /* apply only the first this many updates (0: all) */
	/* The installed version ("2.0.2") when there is no version file. */
	const char *from;
	/* A log line ("[update] ..."), from the worker thread. */
	void (*log)(void *user, const char *line);
	/* The progress, a few times a second at most, from the worker. */
	void (*progress)(void *user, const struct XuProgress *p);
	void *user;
};

/*
 * Runs to the end on the calling thread. Returns 0 when done, up to date
 * or checked, -1 on failure, -2 when cancelled (any thread may set *cancel
 * non-zero). p, if given, gets the last progress.
 */
int xu_run(const struct XuOptions *o, int *cancel, struct XuProgress *p);

/*
 * The same on a worker thread with 256 KB of stack, for a menu that keeps
 * drawing.
 */
struct XuJob;
struct XuJob *xu_start(const struct XuOptions *o);
/* A copy of the latest progress. */
void xu_poll(struct XuJob *j, struct XuProgress *out);
int xu_finished(struct XuJob *j);
void xu_cancel(struct XuJob *j);
/* Waits, frees the job and returns xu_run's result. */
int xu_join(struct XuJob *j);

const char *xu_phase_name(enum XuPhase p);

#ifdef __cplusplus
}
#endif
