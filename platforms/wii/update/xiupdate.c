/*
 * An update from start to end: the list, the installed version, then for each
 * pending update the download, the unpacking over the game folder, its
 * deleteFiles removed and the version file written, in that order.
 */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "xu_internal.h"

#define DEFAULT_GAME "sd:/xi/FINAL FANTASY XI"
#define DEFAULT_API "https://api.horizonxi.com/api/v1/launcher"
#define MARGIN (4u << 20)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* Tests: cancel after this many files written (0: never). */
int xu_test_stop_extract;
int xu_test_stop_pieces; /* tests: same, after this many pieces */

struct Run {
	const struct XuOptions *o;
	int *cancel;
	struct XuProgress p;
	char game[256], work[256];
	uint64_t last;
};

static void say(struct Run *r, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void say(struct Run *r, const char *fmt, ...)
{
	if (!r->o->log)
		return;
	char line[320];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	r->o->log(r->o->user, line);
}

static void tell(struct Run *r, int force)
{
	uint64_t now = xu_now_ms();

	if (!r->o->progress || (!force && now - r->last < 250))
		return;
	r->last = now;
	r->o->progress(r->o->user, &r->p);
}

static int fail(struct Run *r, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static int fail(struct Run *r, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(r->p.error, sizeof(r->p.error), fmt, ap);
	va_end(ap);
	r->p.phase = XU_FAILED;
	say(r, "[update] failed: %s", r->p.error);
	tell(r, 1);
	return -1;
}

static int on_cancel(struct Run *r)
{
	r->p.phase = XU_CANCELLED;
	say(r, "[update] cancelled (run it again to go on from here)");
	tell(r, 1);
	return -2;
}

const char *xu_phase_name(enum XuPhase p)
{
	static const char *const n[] = {
		"idle",	       "checking",  "trackers",	  "metadata",
		"downloading", "verifying", "extracting", "deleting",
		"done",	       "failed",    "cancelled"
	};
	return (unsigned int)p < ARRAY_SIZE(n) ? n[p] : "?";
}

static uint64_t free_space(const char *path)
{
	struct statvfs v;

	if (statvfs(path, &v))
		return 0;
	return (uint64_t)v.f_bavail * (v.f_frsize ? v.f_frsize : v.f_bsize);
}

static void mkdirs(const char *path)
{
	char t[512];

	snprintf(t, sizeof(t), "%s", path);
	for (char *s = strchr(t, '/'); s; s = strchr(s + 1, '/')) {
		if (s == t || s[-1] == ':')
			continue;
		*s = 0;
		mkdir(t, 0755);
		*s = '/';
	}
	mkdir(t, 0755);
}

static void parent_of(const char *path, char *out, size_t n)
{
	snprintf(out, n, "%s", path);
	size_t k = strlen(out);

	while (k > 1 && out[k - 1] == '/')
		out[--k] = 0;
	char *s = strrchr(out, '/');

	if (s && s > out && s[-1] != ':')
		*s = 0;
	else if (s)
		s[1] = 0;
}

static char *slurp(const char *path, size_t max)
{
	FILE *f = fopen(path, "rb");

	if (!f)
		return NULL;
	char *b = (char *)malloc(max + 1);
	size_t n = b ? fread(b, 1, max, f) : 0;

	fclose(f);
	if (b)
		b[n] = 0;
	return b;
}

static void rm_rf(const char *path, int depth)
{
	struct stat st;

	if (stat(path, &st))
		return;
	if (S_ISDIR(st.st_mode) && depth < 16) {
		DIR *d = opendir(path);
		struct dirent *e;

		while (d && (e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			char sub[512];

			snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
			rm_rf(sub, depth + 1);
		}
		if (d)
			closedir(d);
		rmdir(path);
	} else
		remove(path);
}

/* --- the version file --- */
static int version_read(struct Run *r, char *marketing, size_t n, int *number)
{
	char path[300], up[256];

	for (int i = 0; i < 2; ++i) {
		if (i)
			parent_of(r->game, up, sizeof(up));
		snprintf(path, sizeof(path), "%s/version.json",
			 i ? up : r->game);
		char *t = slurp(path, 4096);
		int ok = t && xu_version_file_parse(t, marketing, n, number);

		free(t);
		if (ok) {
			say(r, "[update] installed: %s, update %d (%s)",
			    marketing, *number, path);
			return 1;
		}
	}
	return 0;
}

static int version_write(struct Run *r, const struct XuEntry *e)
{
	char path[300], tmp[310];

	snprintf(path, sizeof(path), "%s/version.json", r->game);
	snprintf(tmp, sizeof(tmp), "%s.xiu", path);
	FILE *f = fopen(tmp, "wb");

	if (!f)
		return -1;
	int ok = fprintf(f, "{\"version\":\"%s\",\"update\":%d}\n",
			 e->marketing, e->version) > 0;
	ok &= fflush(f) == 0;
	fsync(fileno(f));
	ok &= fclose(f) == 0;
	if (!ok)
		return remove(tmp), -1;
	remove(path);
	return rename(tmp, path) ? -1 : 0;
}

/* --- unpacking --- */
struct Out {
	struct Run *r;
	int fd;
};

static int out_write(void *u, const uint8_t *p, size_t n)
{
	struct Out *o = (struct Out *)u;

	if (xu_cancelled(o->r->cancel))
		return -1;
	for (size_t done = 0; done < n;) {
		long k = (long)write(o->fd, p + done, n - done);

		if (k <= 0)
			return -1;
		done += (size_t)k;
	}
	o->r->p.done += n;
	tell(o->r, 0);
	return 0;
}

static int extract(struct Run *r, const char *zpath)
{
	char err[200];
	struct XuZip *z = xu_zip_open(zpath, err, sizeof(err));

	if (!z)
		return fail(r, "%s", err);
	int n = xu_zip_count(z), files = 0, skipped = 0, rc = 0;
	uint64_t total = 0, grow = 0, biggest = 0;
	struct XuZipEntry *e = (struct XuZipEntry *)malloc(sizeof(*e));
	char rel[512], dest[800], tmp[820];

	if (!e) {
		xu_zip_close(z);
		return fail(r, "out of memory");
	}
	/*
	 * The room it needs: what grows, plus the largest file twice over,
	 * since its new copy sits beside the old one for a moment.
	 */
	for (int i = 0; i < n; ++i) {
		if (xu_zip_entry(z, i, e) || e->dir)
			continue;
		int m = xu_map_path(e->name, rel, sizeof(rel));

		if (m < 0) {
			rc = fail(r, "%s: an unsafe path in the zip (%.80s)",
				  zpath, e->name);
			goto out;
		}
		if (m == 0)
			continue;
		struct stat st;

		snprintf(dest, sizeof(dest), "%s/%s", r->game, rel);
		uint64_t had = stat(dest, &st) ? 0 : (uint64_t)st.st_size;

		total += e->usize;
		grow += e->usize > had ? e->usize - had : 0;
		biggest = e->usize > biggest ? e->usize : biggest;
	}
	uint64_t fr = free_space(r->game);

	if (fr && fr < grow + biggest + MARGIN) {
		rc = fail(
			r,
			"not enough room where the game is: %llu MB needed, %llu MB free",
			(unsigned long long)((grow + biggest + MARGIN) >> 20),
			(unsigned long long)(fr >> 20));
		goto out;
	}
	r->p.phase = XU_EXTRACT;
	r->p.done = 0;
	r->p.total = total;
	tell(r, 1);
	for (int i = 0; i < n; ++i) {
		if (xu_cancelled(r->cancel)) {
			rc = -2;
			goto out;
		}
		if (xu_zip_entry(z, i, e) || e->dir)
			continue;
		int m = xu_map_path(e->name, rel, sizeof(rel));

		if (m <= 0) {
			if (skipped++ < 8)
				say(r,
				    "[update] left out (not the game's): %.200s",
				    e->name);
			continue;
		}
		snprintf(dest, sizeof(dest), "%s/%s", r->game, rel);
		snprintf(tmp, sizeof(tmp), "%s.xiu", dest);
		char dir[800];

		parent_of(dest, dir, sizeof(dir));
		mkdirs(dir);
		struct Out o = { r, open(tmp, O_WRONLY | O_CREAT | O_TRUNC,
					 0644) };

		if (o.fd < 0) {
			rc = fail(r, "cannot write %s", tmp);
			goto out;
		}
		int x = xu_zip_extract(z, e, out_write, &o, err, sizeof(err));
		int synced = fsync(o.fd) == 0;

		if (close(o.fd) || !synced) {
			x = x ? x : -1;
			snprintf(err, sizeof(err),
				 "cannot write %.150s (card full?)", tmp);
		}
		if (x) {
			remove(tmp);
			if (x == -3 && xu_cancelled(r->cancel))
				rc = -2;
			else
				rc = fail(r, "%s",
					  x == -3 ?
						  "cannot write (card full?)" :
						  err);
			goto out;
		}
		remove(dest);
		if (rename(tmp, dest)) {
			rc = fail(r, "cannot rename %s", tmp);
			goto out;
		}
		files++;
		if (xu_test_stop_extract && files >= xu_test_stop_extract) {
			rc = -2;
			goto out;
		}
	}
	r->p.skipped += skipped;
	say(r,
	    "[update] %s: %d files written (%llu bytes), %d outside the game folder left out",
	    zpath, files, (unsigned long long)total, skipped);
out:
	free(e);
	xu_zip_close(z);
	return rc;
}

/* --- the run --- */
struct BtUser {
	struct Run *r;
};

static void bt_log(void *u, const char *line)
{
	struct Run *r = ((struct BtUser *)u)->r;

	if (r->o->log)
		r->o->log(r->o->user, line);
}

static void bt_progress(void *u, enum XuPhase ph, uint64_t done, uint64_t total,
			uint32_t rate, int peers, int known)
{
	struct Run *r = ((struct BtUser *)u)->r;

	r->p.phase = ph;
	r->p.done = done;
	r->p.total = total;
	r->p.rate = rate;
	r->p.peers = peers;
	r->p.peers_known = known;
	tell(r, 0);
}

static int apply_one(struct Run *r, const struct XuEntry *e)
{
	char err[200], zpath[512];
	struct XuMagnet m;

	if (!xu_magnet_parse(e->magnet, &m, err, sizeof(err)))
		return fail(r, "update %d: %s", e->version, err);
	snprintf(r->p.file, sizeof(r->p.file), "%.63s", m.name);
	say(r, "[update] %d of %d: %s (%s, update %d), %llu bytes", r->p.index,
	    r->p.pending, m.name, e->marketing, e->version,
	    (unsigned long long)m.length);
	/*
	 * Room for the download. What is already on the card counts as there.
	 */
	char part[600];
	struct stat st;

	snprintf(part, sizeof(part), "%s/%s.part", r->work, m.name);
	uint64_t have = stat(part, &st) ? 0 : (uint64_t)st.st_size;

	snprintf(part, sizeof(part), "%s/%s", r->work, m.name);
	if (!stat(part, &st))
		have = (uint64_t)st.st_size;
	uint64_t fr = free_space(r->work);

	if (fr && m.length > have && fr < m.length - have + MARGIN) {
		xu_magnet_free(&m);
		return fail(
			r,
			"not enough room for %s: %llu MB needed, %llu MB free",
			e->zip,
			(unsigned long long)((m.length - have + MARGIN) >> 20),
			(unsigned long long)(fr >> 20));
	}
	struct BtUser bu = { r };
	struct XuBtCtx c;

	memset(&c, 0, sizeof(c));
	c.magnet = &m;
	c.work_dir = r->work;
	c.max_peers = r->o->max_peers;
	c.cancel = r->cancel;
	c.log = bt_log;
	c.progress = bt_progress;
	c.user = &bu;
	c.stop_after = xu_test_stop_pieces;
	c.fixed_peers = NULL;
	c.nfixed = 0;
	int x = xu_bt_fetch(&c, zpath, sizeof(zpath), err, sizeof(err));

	xu_magnet_free(&m);
	if (x == -2)
		return -2;
	if (x)
		return fail(r, "%s: %s", e->zip, err);
	x = extract(r, zpath);
	if (x)
		return x;
	r->p.phase = XU_DELETE;
	tell(r, 1);
	for (int i = 0; i < e->ndelete; ++i) {
		char rel[512], dest[800];
		int k = xu_map_path(e->del[i], rel, sizeof(rel));

		if (k <= 0)
			continue;
		snprintf(dest, sizeof(dest), "%s/%s", r->game, rel);
		rm_rf(dest, 0);
		say(r, "[update] removed %s", dest);
	}
	if (version_write(r, e))
		return fail(r, "cannot write %s/version.json", r->game);
	r->p.installed = e->version;
	snprintf(r->p.installed_name, sizeof(r->p.installed_name), "%s",
		 e->marketing);
	say(r, "[update] now at %s (update %d)", e->marketing, e->version);
	remove(zpath);
	snprintf(part, sizeof(part), "%s.info", zpath);
	remove(part);
	return 0;
}

int xu_run(const struct XuOptions *o, int *cancel, struct XuProgress *out)
{
	struct Run *r = (struct Run *)calloc(1, sizeof(*r));

	if (!r)
		return -1;
	r->o = o;
	r->cancel = cancel;
	r->p.installed = -1;
	snprintf(r->game, sizeof(r->game), "%s",
		 o->game_dir && *o->game_dir ? o->game_dir : DEFAULT_GAME);
	size_t gl = strlen(r->game);

	while (gl > 1 && r->game[gl - 1] == '/')
		r->game[--gl] = 0;
	if (o->work_dir && *o->work_dir)
		snprintf(r->work, sizeof(r->work), "%s", o->work_dir);
	else {
		char up[240];

		parent_of(r->game, up, sizeof(up));
		snprintf(r->work, sizeof(r->work), "%s%sxi-update", up,
			 up[strlen(up) - 1] == '/' ? "" : "/");
	}
	const char *api = o->api && *o->api ? o->api :
			  getenv("FFXI_UPDATE_API") ?
					      getenv("FFXI_UPDATE_API") :
					      DEFAULT_API;
	int rc = 0;
	struct XuList l = { 0, NULL };
	char *body = NULL;

	r->p.phase = XU_CHECK;
	tell(r, 1);
	say(r, "[update] game folder %s, downloads in %s", r->game, r->work);
	char marketing[16] = "";
	int number = 0;
	struct stat st;

	if (stat(r->game, &st) || !S_ISDIR(st.st_mode)) {
		rc = fail(r, "no game folder at %s", r->game);
		goto out;
	}
	if (!version_read(r, marketing, sizeof(marketing), &number)) {
		if (!o->from || !*o->from) {
			rc = fail(
				r,
				"no version file (%s/version.json): copy the PC's Game/version.json there, or say which version the game is (FFXI_WII_UPDATE_FROM=2.0.2)",
				r->game);
			goto out;
		}
		snprintf(marketing, sizeof(marketing), "%s", o->from);
		say(r, "[update] installed: %s (as given)", marketing);
	}
	char url[512], err[200];
	size_t bn;

	snprintf(url, sizeof(url), "%s/update-game?ver=0", api);
	xu_net_init();
	if (xu_http_get(url, &body, &bn, 1 << 20, 20000, cancel, err,
			sizeof(err))) {
		rc = xu_cancelled(cancel) ? on_cancel(r) :
					    fail(r, "the update list: %s", err);
		goto out;
	}
	if (!xu_list_parse(body, &l, err, sizeof(err)) || !l.n) {
		rc = fail(r, "the update list: %s", l.n ? err : "empty");
		goto out;
	}
	const struct XuEntry *last = &l.e[l.n - 1];

	r->p.latest = last->version;
	snprintf(r->p.latest_name, sizeof(r->p.latest_name), "%s",
		 last->marketing);
	r->p.installed = xu_installed_number(&l, marketing, number);
	snprintf(r->p.installed_name, sizeof(r->p.installed_name), "%s",
		 marketing);
	if (r->p.installed < 0) {
		rc = fail(r, "version %s is not in the update list", marketing);
		goto out;
	}
	int first = -1;

	r->p.need_bytes = 0;
	for (int i = 0; i < l.n; ++i)
		if (l.e[i].version > r->p.installed && l.e[i].magnet &&
		    l.e[i].magnet[0]) {
			struct XuMagnet m;

			if (first < 0)
				first = i;
			if (o->only > 0 && r->p.pending >= o->only)
				break;
			r->p.pending++;
			if (xu_magnet_parse(l.e[i].magnet, &m, err,
					    sizeof(err))) {
				r->p.need_bytes += m.length;
				xu_magnet_free(&m);
			}
		}
	r->p.free_bytes = free_space(r->game);
	char fr[32] = "free space not known";

	if (r->p.free_bytes)
		snprintf(fr, sizeof(fr), "%llu MB free",
			 (unsigned long long)(r->p.free_bytes >> 20));
	say(r,
	    "[update] installed %s (update %d), latest %s (update %d): %d to apply, %llu bytes to download, %s",
	    marketing, r->p.installed, last->marketing, last->version,
	    r->p.pending, (unsigned long long)r->p.need_bytes, fr);
	if (!r->p.pending) {
		r->p.phase = XU_DONE;
		say(r, "[update] up to date");
		tell(r, 1);
		goto out;
	}
	if (!o->apply) {
		r->p.phase = XU_DONE;
		tell(r, 1);
		goto out;
	}
	mkdirs(r->work);
	for (int i = first, k = 0; i < l.n && k < r->p.pending; ++i) {
		if (l.e[i].version <= r->p.installed || !l.e[i].magnet ||
		    !l.e[i].magnet[0])
			continue;
		r->p.index = ++k;
		rc = apply_one(r, &l.e[i]);
		if (rc == -2 || xu_cancelled(cancel)) {
			rc = on_cancel(r);
			goto out;
		}
		if (rc)
			goto out;
	}
	r->p.phase = XU_DONE;
	say(r, "[update] done: %s", r->p.installed_name);
	tell(r, 1);
out:
	free(body);
	xu_list_free(&l);
	if (out)
		*out = r->p;
	free(r);
	return rc;
}

/* --- the worker thread --- */
struct XuJob {
	struct XuOptions o;
	void (*progress)(void *user, const struct XuProgress *p);
	void *user;
	pthread_t t;
	pthread_mutex_t lock;
	struct XuProgress p;
	int cancel, finished;
	int rc;
};

static void job_progress(void *u, const struct XuProgress *p)
{
	struct XuJob *j = (struct XuJob *)u;

	pthread_mutex_lock(&j->lock);
	j->p = *p;
	pthread_mutex_unlock(&j->lock);
	if (j->progress)
		j->progress(j->user, p);
}

static void job_log(void *u, const char *line)
{
	struct XuJob *j = (struct XuJob *)u;

	j->o.log(j->user, line);
}

static void *job_main(void *a)
{
	struct XuJob *j = (struct XuJob *)a;

	if (xi_tls_thread_init)
		xi_tls_thread_init();
	struct XuOptions o = j->o;

	o.progress = job_progress;
	o.log = j->o.log ? job_log : NULL;
	o.user = j;
	struct XuProgress last;

	j->rc = xu_run(&o, &j->cancel, &last);
	pthread_mutex_lock(&j->lock);
	j->p = last;
	pthread_mutex_unlock(&j->lock);
	__atomic_store_n(&j->finished, 1, __ATOMIC_RELEASE);
	if (xi_tls_thread_exit)
		xi_tls_thread_exit();
	return NULL;
}

struct XuJob *xu_start(const struct XuOptions *o)
{
	struct XuJob *j = (struct XuJob *)calloc(1, sizeof(*j));

	if (!j)
		return NULL;
	j->o = *o;
	j->progress = o->progress;
	j->user = o->user;
	j->p.phase = XU_CHECK;
	pthread_mutex_init(&j->lock, NULL);
	pthread_attr_t at;

	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256 * 1024);
	if (pthread_create(&j->t, &at, job_main, j)) {
		pthread_mutex_destroy(&j->lock);
		free(j);
		return NULL;
	}
	return j;
}

void xu_poll(struct XuJob *j, struct XuProgress *out)
{
	pthread_mutex_lock(&j->lock);
	*out = j->p;
	pthread_mutex_unlock(&j->lock);
}

int xu_finished(struct XuJob *j)
{
	return __atomic_load_n(&j->finished, __ATOMIC_ACQUIRE);
}

void xu_cancel(struct XuJob *j)
{
	__atomic_store_n(&j->cancel, 1, __ATOMIC_RELAXED);
}

int xu_join(struct XuJob *j)
{
	pthread_join(j->t, NULL);
	int rc = j->rc;

	pthread_mutex_destroy(&j->lock);
	free(j);
	return rc;
}
