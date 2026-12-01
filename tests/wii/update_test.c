/*
 * The Wii's game updater (HorizonXI's updates on the console) on the host.
 * update_test.py builds the fixtures and the swarm and drives this program.
 *
 * update_test unit <fixtures>
 *	The parsers (bencode, magnets, URLs, tracker replies, the info
 *	dictionary, the update list, versions, paths), SHA-1 and CRC-32, and
 *	the zips in <fixtures> unpacked and compared with their sources.
 *
 * update_test run [--game D] [--work D] [--api URL] [--apply] [--only N]
 *		   [--from V] [--loopback] [--stop-pieces N]
 *		   [--stop-extract N] [--thread]
 *	xu_run as the console's FFXI_WII_UPDATE runs it. Prints
 *	"result rc=.. phase=.. installed=.." last.
 *
 * Build it with -D_GNU_SOURCE -Iplatforms/wii/update, the updater's sources
 * (xiupdate.c, xu_util.c, xu_inflate.c, xu_zip.c, xu_net.c, xu_bt.c) and
 * -lpthread.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xu_internal.h"

extern int xu_test_stop_extract, xu_test_stop_pieces;

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static int g_fail, g_pass;
#define CHECK(c, what)                                                \
	do {                                                          \
		if (c)                                                \
			g_pass++;                                     \
		else                                                  \
			g_fail++, printf("FAIL %s:%d %s\n", __FILE__, \
					 __LINE__, what);             \
	} while (0)

static void hex(const uint8_t *p, int n, char *out)
{
	for (int i = 0; i < n; ++i)
		snprintf(out + 2 * i, 3, "%02x", p[i]);
}

static void test_hashes(void)
{
	uint8_t h[20];
	char s[41];

	xu_sha1("abc", 3, h);
	hex(h, 20, s);
	CHECK(!strcmp(s, "a9993e364706816aba3e25717850c26c9cd0d89d"),
	      "sha1 abc");
	xu_sha1("", 0, h);
	hex(h, 20, s);
	CHECK(!strcmp(s, "da39a3ee5e6b4b0d3255bfef95601890afd80709"),
	      "sha1 empty");
	const char *m =
		"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	xu_sha1(m, strlen(m), h);
	hex(h, 20, s);
	CHECK(!strcmp(s, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"),
	      "sha1 448 bits");
	/* a million a's, fed in uneven pieces */
	struct XuSha1 c;

	xu_sha1_init(&c);
	char a[1000];

	memset(a, 'a', sizeof(a));
	size_t left = 1000000;

	for (size_t k = 1; left; k = k % 997 + 1) {
		size_t n = k < left ? k : left;

		xu_sha1_update(&c, a, n);
		left -= n;
	}
	xu_sha1_final(&c, h);
	hex(h, 20, s);
	CHECK(!strcmp(s, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"),
	      "sha1 million a");
	uint32_t t[256];

	xu_crc32_table(t);
	CHECK(xu_crc32(t, 0, "123456789", 9) == 0xCBF43926u, "crc32");
	CHECK(xu_crc32(t, xu_crc32(t, 0, "1234", 4), "56789", 5) == 0xCBF43926u,
	      "crc32 in parts");
}

static void test_bencode(void)
{
	const char *d = "d3:bar4:spam3:fooi42e4:listl1:ai-3ee4:dictd1:xi1eee";
	const char *end = d + strlen(d), *ve;
	int64_t v = 0;
	size_t n;

	CHECK(xu_ben_skip(d, end, 0) == end, "skip dict");
	CHECK(xu_ben_int(xu_ben_get(d, end, "foo", &ve), end, &v) && v == 42,
	      "int");
	const char *s = xu_ben_str(xu_ben_get(d, end, "bar", &ve), end, &n);

	CHECK(s && n == 4 && !memcmp(s, "spam", 4), "string");
	const char *dd = xu_ben_get(d, end, "dict", &ve);

	CHECK(dd && xu_ben_int(xu_ben_get(dd, ve, "x", NULL), ve, &v) && v == 1,
	      "nested");
	CHECK(!xu_ben_get(d, end, "nope", NULL), "missing key");
	CHECK(!xu_ben_skip("d3:bar", (const char *)"d3:bar" + 6, 0),
	      "cut short");
	CHECK(!xu_ben_skip("5:abc", (const char *)"5:abc" + 5, 0),
	      "string past end");
	CHECK(xu_ben_int("i-7e", (const char *)"i-7e" + 4, &v) && v == -7,
	      "negative");
	char deep[200];

	memset(deep, 'l', 100);
	memset(deep + 100, 'e', 100);
	CHECK(!xu_ben_skip(deep, deep + 200, 0), "too deep");
}

static const char *MAG =
	"magnet:?xt=urn:btih:13351bc6a42c6363bf6666ba9cac510e339a79dc&dn=HorizonXI-2_0_5.zip&xl=18945091&tr=udp%3A%2F%2Ftracker.opentrackr.org%3A1337%2Fannounce&tr=http%3A%2F%2Fbt1.archive.org%3A6969%2Fannounce&tr=https%3A%2F%2Ftracker.zhuqiy.com%3A443%2Fannounce&tr=udp%3A%2F%2Ftracker.opentrackr.org%3A1337%2Fannounce";

static void test_magnet(void)
{
	struct XuMagnet m;
	char err[160], s[41];

	CHECK(xu_magnet_parse(MAG, &m, err, sizeof(err)), "magnet");
	hex(m.hash, 20, s);
	CHECK(!strcmp(s, "13351bc6a42c6363bf6666ba9cac510e339a79dc"),
	      "magnet hash");
	CHECK(!strcmp(m.name, "HorizonXI-2_0_5.zip"), "magnet name");
	CHECK(m.length == 18945091, "magnet xl");
	CHECK(m.ntr == 3 &&
		      !strcmp(m.tr[0],
			      "udp://tracker.opentrackr.org:1337/announce"),
	      "magnet trackers (one twice)");
	xu_magnet_free(&m);
	/* base32: the same hash */
	CHECK(xu_magnet_parse(
		      "magnet:?xt=urn:btih:CM2RXRVEFRRWHP3GM25JZLCRBYZZU6O4&dn=../x",
		      &m, err, sizeof(err)),
	      "base32");
	hex(m.hash, 20, s);
	CHECK(!strcmp(s, "13351bc6a42c6363bf6666ba9cac510e339a79dc"),
	      "base32 hash");
	CHECK(!strcmp(m.name, "13351bc6a42c6363bf6666ba9cac510e339a79dc"),
	      "an unsafe name replaced by the hash");
	xu_magnet_free(&m);
	CHECK(!xu_magnet_parse("magnet:?dn=x", &m, err, sizeof(err)),
	      "no hash");
	CHECK(!xu_magnet_parse("http://x", &m, err, sizeof(err)),
	      "not a magnet");
	struct XuUrl u;

	CHECK(xu_url_parse("udp://tracker.opentrackr.org:1337/announce", &u) &&
		      u.scheme == 2 && u.port == 1337 &&
		      !strcmp(u.host, "tracker.opentrackr.org") &&
		      !strcmp(u.path, "/announce"),
	      "udp url");
	CHECK(xu_url_parse(
		      "https://api.horizonxi.com/api/v1/launcher/update-game?ver=0",
		      &u) &&
		      u.scheme == 1 && u.port == 443 &&
		      !strcmp(u.path, "/api/v1/launcher/update-game?ver=0"),
	      "https url");
	CHECK(xu_url_parse("http://h:8080", &u) && u.port == 8080 &&
		      !strcmp(u.path, "/"),
	      "http url without path");
	CHECK(!xu_url_parse("udp://h/announce", &u), "udp without a port");
	CHECK(!xu_url_parse("ftp://h/", &u), "other scheme");
}

static void test_tracker_reply(void)
{
	struct XuPeerAddr p[8];
	char err[160];
	/*
	 * compact: 93.184.216.34:6881 and 10.0.0.2:51413, then the first again
	 */
	static const char c[] =
		"d8:intervali1800e5:peers18:\x5d\xb8\xd8\x22\x1a\xe1\x0a\x00\x00\x02\xc8\xd5\x5d\xb8\xd8\x22\x1a\xe1\x65";
	int n = xu_tracker_http_reply(c, sizeof(c) - 1, p, 0, 8, err,
				      sizeof(err));
	CHECK(n == 2 && p[0].ip == 0x5db8d822u && p[0].port == 6881 &&
		      p[1].port == 51413,
	      "compact peers");
	static const char l[] =
		"d5:peersld2:ip11:203.0.113.94:porti6882eed2:ip3:::14:porti1eeee";
	n = xu_tracker_http_reply(l, sizeof(l) - 1, p, 2, 8, err, sizeof(err));
	CHECK(n == 1 && p[2].ip == 0xCB007109u && p[2].port == 6882,
	      "dictionary peers (IPv6 left out)");
	static const char f[] = "d14:failure reason9:not founde";

	CHECK(xu_tracker_http_reply(f, sizeof(f) - 1, p, 0, 8, err,
				    sizeof(err)) < 0 &&
		      strstr(err, "not found"),
	      "failure");
	CHECK(xu_tracker_http_reply("<html>", 6, p, 0, 8, err, sizeof(err)) < 0,
	      "not bencode");
	CHECK(xu_add_peer(p, 0, 8, 0x7F000001u, 80) == 0, "loopback refused");
	CHECK(xu_add_peer(p, 0, 8, 0xE0000001u, 80) == 0, "multicast refused");
}

static void test_info(void)
{
	/* 3 pieces of 16 KB, the last short */
	enum { PL = 16384, LEN = 2 * PL + 1000 };
	uint8_t *data = (uint8_t *)malloc(LEN);

	for (int i = 0; i < LEN; ++i)
		data[i] = (uint8_t)(i * 7 + (i >> 9));
	char d[512];
	int o = snprintf(
		d, sizeof(d),
		"d6:lengthi%de4:name5:a.zip12:piece lengthi%de6:pieces60:", LEN,
		PL);
	for (int i = 0; i < 3; ++i)
		xu_sha1(data + i * PL, i < 2 ? PL : LEN - 2 * PL,
			(uint8_t *)d + o + 20 * i);
	o += 60;
	d[o++] = 'e';
	struct XuInfo in;
	char err[160];

	CHECK(xu_info_parse(d, (size_t)o, &in, err, sizeof(err)), "info");
	CHECK(in.length == LEN && in.piece_len == PL && in.npieces == 3 &&
		      !strcmp(in.name, "a.zip"),
	      "info fields");
	uint8_t h[20];

	xu_sha1(data + 2 * PL, LEN - 2 * PL, h);
	CHECK(!memcmp(h, in.hashes + 40, 20), "the last piece's hash");
	data[PL + 5] ^= 1;
	xu_sha1(data + PL, PL, h);
	CHECK(memcmp(h, in.hashes + 20, 20), "a changed piece fails its check");
	d[o - 2] ^= 0; /* (unchanged) */
	char bad[512];
	int bo = snprintf(bad, sizeof(bad),
			  "d6:lengthi%de12:piece lengthi%de6:pieces20:", LEN,
			  PL);
	memset(bad + bo, 0, 20);
	bad[bo + 20] = 'e';
	CHECK(!xu_info_parse(bad, (size_t)bo + 21, &in, err, sizeof(err)),
	      "too few hashes");
	static const char multi[] =
		"d5:filesle4:name1:x12:piece lengthi16384e6:pieces0:e";
	CHECK(!xu_info_parse(multi, sizeof(multi) - 1, &in, err, sizeof(err)),
	      "several files refused");
	uint8_t bits[2] = { 0xA0, 0x80 };

	CHECK(xu_state_count(bits, 9) == 3, "state bits");
	free(data);
}

static const char *LIST =
	"[{\"deleteFiles\":[],\"updateZipName\":\"\",\"updateMagnetLink\":\"\",\"version\":1,\"marketingVersion\":\"1.0.0\"}, {\"deleteFiles\":[\"addons/chatfix\",\"SquareEnix/FINAL FANTASY XI/sound/a.bgw\"],\"updateZipName\":\"HorizonXI-1_1.zip\",\"updateMagnetLink\":\"magnet:?xt=urn:btih:850208ffb32bc0b99c3d6266824a87b8d0516663&dn=HorizonXI-1_1.zip\",\"version\":2,\"marketingVersion\":\"1.1.0\"},{\"version\":21,\"marketingVersion\":\"2.0.2\",\"updateZipName\":\"b.zip\",\"updateMagnetLink\":\"magnet:?xt=urn:btih:11c2d4a57d07745e55ae780db3bd1ebe019dc92a\",\"deleteFiles\":[],\"extra\":{\"a\":[1,2,{\"b\":null}],\"t\":true}},{\"version\":20,\"marketingVersion\":\"2.0.2\",\"updateZipName\":\"b\\u0041.zip\",\"updateMagnetLink\":\"m\",\"deleteFiles\":[]},{\"version\":24,\"marketingVersion\":\"2.0.10\",\"updateZipName\":\"c\\\"q.zip\",\"updateMagnetLink\":\"m\",\"deleteFiles\":[]}]";

static void test_list(void)
{
	struct XuList l;
	char err[160];

	CHECK(xu_list_parse(LIST, &l, err, sizeof(err)) && l.n == 5, "list");
	CHECK(l.e[0].version == 1 && l.e[2].version == 20 &&
		      l.e[3].version == 21 && l.e[4].version == 24,
	      "sorted");
	CHECK(l.e[1].ndelete == 2 &&
		      !strcmp(l.e[1].del[1],
			      "SquareEnix/FINAL FANTASY XI/sound/a.bgw"),
	      "deleteFiles");
	CHECK(!strcmp(l.e[2].zip, "bA.zip") && !strcmp(l.e[4].zip, "c\"q.zip"),
	      "escapes");
	CHECK(xu_installed_number(&l, "2.0.2", 0) == 21,
	      "2.0.2 is update 21 (the later of two)");
	CHECK(xu_installed_number(&l, "2.0.2", 20) == 20,
	      "the number when the file has it");
	CHECK(xu_installed_number(&l, "9.9.9", 0) == -1, "unknown version");
	xu_list_free(&l);
	CHECK(!xu_list_parse("[{\"version\":1,", &l, err, sizeof(err)),
	      "cut short");
	CHECK(!xu_list_parse("{}", &l, err, sizeof(err)), "not an array");
	CHECK(xu_version_cmp("2.0.10", "2.0.9") > 0 &&
		      xu_version_cmp("2.0.2", "2.0.2") == 0 &&
		      xu_version_cmp("1.9.2", "2.0.0") < 0 &&
		      xu_version_cmp("2.0", "2.0.0") == 0,
	      "version order");
	char mk[16];
	int num;

	CHECK(xu_version_file_parse("{ \"version\": \"2.0.2\" }", mk,
				    sizeof(mk), &num) &&
		      !strcmp(mk, "2.0.2") && num == 0,
	      "version file (the PC's)");
	CHECK(xu_version_file_parse("{\"version\":\"2.0.5\",\"update\":24}\n",
				    mk, sizeof(mk), &num) &&
		      num == 24,
	      "ours");
	CHECK(!xu_version_file_parse("{\"foo\":1}", mk, sizeof(mk), &num),
	      "no version");
	CHECK(!xu_version_file_parse("garbage", mk, sizeof(mk), &num),
	      "not JSON");
}

static void test_paths(void)
{
	char o[256];

	CHECK(xu_map_path("SquareEnix/FINAL FANTASY XI/ROM/1/2.DAT", o,
			  sizeof(o)) == 1 &&
		      !strcmp(o, "ROM/1/2.DAT"),
	      "game file");
	CHECK(xu_map_path("SquareEnix\\FINAL FANTASY XI\\sound\\win\\a.bgw", o,
			  sizeof(o)) == 1 &&
		      !strcmp(o, "sound/win/a.bgw"),
	      "backslashes");
	CHECK(xu_map_path("squareenix/final fantasy xi/x.dat", o, sizeof(o)) ==
		      1,
	      "any case");
	CHECK(xu_map_path("addons/chatfix/chatfix.lua", o, sizeof(o)) == 0,
	      "Ashita's: left out");
	CHECK(xu_map_path("SquareEnix/FINAL FANTASY XI/", o, sizeof(o)) == 0,
	      "the folder itself");
	CHECK(xu_map_path("SquareEnix/FINAL FANTASY XI/../../x", o,
			  sizeof(o)) == -1,
	      "..");
	CHECK(xu_map_path("/etc/x", o, sizeof(o)) == -1, "absolute");
	CHECK(xu_map_path("C:/x", o, sizeof(o)) == -1, "a drive");
	CHECK(xu_map_path("SquareEnix/FINAL FANTASY XI/./x", o, sizeof(o)) ==
		      -1,
	      ".");
}

/* zips */
struct Cmp {
	FILE *f;
	int same;
	uint64_t n;
};

static int cmp_out(void *u, const uint8_t *p, size_t n)
{
	struct Cmp *c = (struct Cmp *)u;
	uint8_t b[65536];

	while (n) {
		size_t k = n < sizeof(b) ? n : sizeof(b);

		if (!c->f || fread(b, 1, k, c->f) != k || memcmp(b, p, k))
			c->same = 0;
		p += k;
		n -= k;
		c->n += k;
	}
	return 0;
}

static void test_zips(const char *fx)
{
	static const char *const zips[] = { "stored.zip", "deflate.zip",
					    "fast.zip",	  "level0.zip",
					    "zip64.zip",  "mixed.zip" };
	char path[1100], err[200];

	for (size_t z = 0; z < ARRAY_SIZE(zips); ++z) {
		snprintf(path, sizeof(path), "%s/%s", fx, zips[z]);
		struct XuZip *zp = xu_zip_open(path, err, sizeof(err));

		CHECK(zp != NULL, zips[z]);
		if (!zp) {
			printf("  %s\n", err);
			continue;
		}
		int files = 0, ok = 0;

		for (int i = 0; i < xu_zip_count(zp); ++i) {
			struct XuZipEntry e;

			if (xu_zip_entry(zp, i, &e) || e.dir)
				continue;
			files++;
			snprintf(path, sizeof(path), "%s/src/%s", fx, e.name);
			struct Cmp c = { fopen(path, "rb"), 1, 0 };
			int r = xu_zip_extract(zp, &e, cmp_out, &c, err,
					       sizeof(err));
			if (c.f) {
				c.same &= fgetc(c.f) == EOF;
				fclose(c.f);
			}
			if (!r && c.same)
				ok++;
			else
				printf("  %s %s: r=%d same=%d %s\n", zips[z],
				       e.name, r, c.same, r ? err : "");
		}
		char what[64];

		snprintf(what, sizeof(what), "%s: every file the same",
			 zips[z]);
		CHECK(files > 0 && ok == files, what);
		xu_zip_close(zp);
	}
	/*
	 * a zip with one byte of its deflate data changed: refused (the CRC or
	 * the stream)
	 */
	snprintf(path, sizeof(path), "%s/corrupt.zip", fx);
	struct XuZip *zp = xu_zip_open(path, err, sizeof(err));

	CHECK(zp != NULL, "corrupt.zip opens");
	if (zp) {
		struct XuZipEntry e;
		struct Cmp c = { NULL, 1, 0 };

		CHECK(!xu_zip_entry(zp, 0, &e) &&
			      xu_zip_extract(zp, &e, cmp_out, &c, err,
					     sizeof(err)) == -1,
		      "corrupt data refused");
		xu_zip_close(zp);
	}
	snprintf(path, sizeof(path), "%s/src/text.txt", fx);
	CHECK(xu_zip_open(path, err, sizeof(err)) == NULL, "not a zip");
}

/* run */
static void on_log(void *u, const char *line)
{
	(void)u;
	printf("%s\n", line);
	fflush(stdout);
}

static void on_progress(void *u, const struct XuProgress *p)
{
	static enum XuPhase last = XU_IDLE;
	(void)u;
	if (p->phase != last)
		printf("[progress] %s\n", xu_phase_name(p->phase)),
			last = p->phase;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "unit")) {
		test_hashes();
		test_bencode();
		test_magnet();
		test_tracker_reply();
		test_info();
		test_list();
		test_paths();
		test_zips(argv[2]);
		printf("update-test unit: %d passed, %d failed\n", g_pass,
		       g_fail);
		return g_fail ? 1 : 0;
	}
	if (argc >= 2 && !strcmp(argv[1], "run")) {
		struct XuOptions o;

		memset(&o, 0, sizeof(o));
		int thread = 0;

		for (int i = 2; i < argc; ++i) {
			const char *a = argv[i];
			const char *v = i + 1 < argc ? argv[i + 1] : "";

			if (!strcmp(a, "--game")) {
				o.game_dir = v;
				++i;
			} else if (!strcmp(a, "--work")) {
				o.work_dir = v;
				++i;
			} else if (!strcmp(a, "--api")) {
				o.api = v;
				++i;
			} else if (!strcmp(a, "--from")) {
				o.from = v;
				++i;
			} else if (!strcmp(a, "--only")) {
				o.only = atoi(v);
				++i;
			} else if (!strcmp(a, "--peers")) {
				o.max_peers = atoi(v);
				++i;
			} else if (!strcmp(a, "--apply"))
				o.apply = 1;
			else if (!strcmp(a, "--loopback"))
				xu_loopback_ok = 1;
			else if (!strcmp(a, "--thread"))
				thread = 1;
			else if (!strcmp(a, "--stop-pieces")) {
				xu_test_stop_pieces = atoi(v);
				++i;
			} else if (!strcmp(a, "--stop-extract")) {
				xu_test_stop_extract = atoi(v);
				++i;
			}
		}
		o.log = on_log;
		o.progress = on_progress;
		struct XuProgress p;
		int rc;

		if (thread) {
			struct XuJob *j = xu_start(&o);

			if (!j)
				return 2;
			while (!xu_finished(j))
				usleep(20000);
			xu_poll(j, &p);
			rc = xu_join(j);
		} else
			rc = xu_run(&o, NULL, &p);
		printf("result rc=%d phase=%s installed=%d latest=%d pending=%d need=%llu skipped=%d error=%s\n",
		       rc, xu_phase_name(p.phase), p.installed, p.latest,
		       p.pending, (unsigned long long)p.need_bytes, p.skipped,
		       p.error);
		return rc == 0 ? 0 : rc == -2 ? 3 : 1;
	}
	fprintf(stderr, "usage: update_test unit <fixtures> | run [options]\n");
	return 2;
}
