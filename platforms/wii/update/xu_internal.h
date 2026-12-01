/* The updater's parts, declared for each other and for the host tests. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "xiupdate.h"

/* Another thread may set the flag at any time. */
static inline int xu_cancelled(const int *cancel)
{
	return cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED);
}

/* The Wii's thread-locals (tls_wii.h), when the program has them. */
int xi_tls_thread_init(void);
void xi_tls_thread_exit(void);
#pragma weak xi_tls_thread_init
#pragma weak xi_tls_thread_exit

/* --- xu_util.c --- */
struct XuSha1 {
	uint32_t h[5];
	uint64_t n;
	uint8_t buf[64];
};
void xu_sha1_init(struct XuSha1 *s);
void xu_sha1_update(struct XuSha1 *s, const void *p, size_t n);
void xu_sha1_final(struct XuSha1 *s, uint8_t out[20]);
void xu_sha1(const void *p, size_t n, uint8_t out[20]);

/* Zip's CRC-32. The caller keeps the 256-word table xu_crc32_table fills. */
void xu_crc32_table(uint32_t t[256]);
uint32_t xu_crc32(const uint32_t t[256], uint32_t crc, const void *p, size_t n);

/* bencode. Each returns the end of the value at p, NULL if malformed. */
const char *xu_ben_skip(const char *p, const char *end, int depth);
/* key's value in the dictionary at p, *vend its end. NULL if none. */
const char *xu_ben_get(const char *p, const char *end, const char *key,
		       const char **vend);
int xu_ben_int(const char *p, const char *end, int64_t *out);
/* A string's bytes, *n its length. NULL if not a string. */
const char *xu_ben_str(const char *p, const char *end, size_t *n);

#define XU_MAX_TRACKERS 64
struct XuMagnet {
	uint8_t hash[20];
	char name[128];
	uint64_t length; /* xl, 0: not given */
	int ntr;
	char *tr[XU_MAX_TRACKERS]; /* heap strings, freed by xu_magnet_free */
};
int xu_magnet_parse(const char *uri, struct XuMagnet *m, char *err,
		    size_t errn);
void xu_magnet_free(struct XuMagnet *m);
size_t xu_url_decode(const char *s, size_t n, char *out, size_t cap);

struct XuUrl {
	int scheme; /* 0 http, 1 https, 2 udp */
	char host[128];
	uint16_t port;
	char path[256]; /* from the first '/', query included; "/" if none */
};
int xu_url_parse(const char *url, struct XuUrl *u);

/* The torrent's info dictionary, single file. */
struct XuInfo {
	char name[128];
	uint64_t length;
	uint32_t piece_len, npieces;
	const uint8_t *hashes; /* npieces * 20, into the dictionary's bytes */
};
int xu_info_parse(const char *d, size_t n, struct XuInfo *out, char *err,
		  size_t errn);

/* The launcher API's update list. */
#define XU_MAX_DELETE 32
struct XuEntry {
	int version;
	char marketing[16];
	char zip[64];
	char *magnet; /* heap */
	int ndelete;
	char *del[XU_MAX_DELETE]; /* heap */
};
struct XuList {
	int n;
	struct XuEntry *e; /* heap, by version ascending */
};
int xu_list_parse(const char *json, struct XuList *l, char *err, size_t errn);
void xu_list_free(struct XuList *l);
/*
 * The install's update number: number when known (> 0), else the highest
 * one with that marketing version.
 */
int xu_installed_number(const struct XuList *l, const char *marketing,
			int number);
/* "2.0.10" against "2.0.9": < 0, 0, > 0. */
int xu_version_cmp(const char *a, const char *b);
/* version.json's "version" and "update" (0 when absent). */
int xu_version_file_parse(const char *text, char *marketing, size_t n,
			  int *number);

/*
 * Maps a zip entry's or a deleteFiles path, relative to HorizonXI's install
 * root, into the game folder. Returns 1 with the path under the game folder
 * in out (forward slashes), 0 when outside it, -1 when unsafe (absolute or
 * with "..").
 */
int xu_map_path(const char *zpath, char *out, size_t cap);

/* --- xu_inflate.c: raw deflate (RFC 1951), streamed --- */
struct XuInflate;
/*
 * in fills buf with up to cap bytes and returns the count: 0 at the end, -1
 * on error. out takes n bytes of output: 0 to go on, -1 to stop.
 */
typedef int (*XuInFn)(void *user, uint8_t *buf, size_t cap);
typedef int (*XuOutFn)(void *user, const uint8_t *p, size_t n);
/*
 * 0 at the stream's end, -1 malformed, -2 the input ended early, -3 out
 * stopped.
 */
int xu_inflate(XuInFn in, XuOutFn out, void *user);

/* --- xu_zip.c --- */
struct XuZipEntry {
	char name[512];
	uint64_t csize, usize, offset; /* offset: of the local header */
	uint32_t crc;
	uint16_t method, flags;
	int dir;
};
struct XuZip;
struct XuZip *xu_zip_open(const char *path, char *err, size_t errn);
int xu_zip_count(const struct XuZip *z);
/* 0, or -1 if malformed. */
int xu_zip_entry(struct XuZip *z, int i, struct XuZipEntry *e);
/*
 * Entry e unpacked and CRC-checked into out, in chunks of up to 64 KB.
 * 0, -1 on bad data, -3 if out stopped.
 */
int xu_zip_extract(struct XuZip *z, const struct XuZipEntry *e, XuOutFn out,
		   void *user, char *err, size_t errn);
void xu_zip_close(struct XuZip *z);

/* --- xu_net.c --- */
uint64_t xu_now_ms(void);
void xu_sleep_ms(int ms);
int xu_net_init(void);
int xu_resolve(const char *host, uint32_t *ip); /* host order */
/*
 * GETs url: the body (heap, NUL-terminated) in *body, its length in *n.
 * 0, or -1 with the reason in err.
 */
int xu_http_get(const char *url, char **body, size_t *n, size_t max,
		int timeout_ms, int *cancel, char *err, size_t errn);

struct XuPeerAddr {
	uint32_t ip; /* host order */
	uint16_t port;
};
struct XuAnnounce {
	uint8_t hash[20], peer_id[20];
	uint64_t left, downloaded;
	uint16_t port;
};
/*
 * Peers from the trackers into peers, up to cap, keeping the n known ones.
 * Stops early once want are known. Returns the count.
 */
int xu_trackers(const struct XuMagnet *m, const struct XuAnnounce *a,
		struct XuPeerAddr *peers, int n, int cap, int want,
		int timeout_ms, int *cancel,
		void (*log)(void *user, const char *line), void *user);
/*
 * A tracker's bencoded HTTP reply into peers. Returns the count added, or
 * -1 with the reason in err.
 */
int xu_tracker_http_reply(const char *b, size_t n, struct XuPeerAddr *peers,
			  int have, int cap, char *err, size_t errn);
int xu_add_peer(struct XuPeerAddr *peers, int n, int cap, uint32_t ip,
		uint16_t port);
extern int xu_loopback_ok; /* tests: accept 127.x peers */
/* A non-blocking socket with its connect started, or -1. */
int xu_tcp_connect(uint32_t ip, uint16_t port);
/* Once writable: 1 connected, 0 not yet, -1 failed. */
int xu_tcp_connected(int s, uint32_t ip, uint16_t port);

/* --- xu_bt.c --- */
struct XuBtCtx {
	const struct XuMagnet *magnet;
	const char *work_dir; /* the .part, .state and .info files go here */
	int max_peers;
	int *cancel;
	void (*log)(void *user, const char *line);
	void (*progress)(void *user, enum XuPhase phase, uint64_t done,
			 uint64_t total, uint32_t rate, int peers, int known);
	void *user;
	/* Tests: these peers instead of asking the trackers. */
	const struct XuPeerAddr *fixed_peers;
	int nfixed;
	/* Tests: stop as cancelled after this many pieces (0: never). */
	int stop_after;
};
/*
 * The magnet's file, complete and checked, into <work_dir>/<name>. 0, -1 on
 * failure (reason in err), -2 when cancelled.
 */
int xu_bt_fetch(const struct XuBtCtx *c, char *out_path, size_t outn, char *err,
		size_t errn);
/* The pieces set in a state file's bit field (for the tests). */
int xu_state_count(const uint8_t *bits, uint32_t npieces);
