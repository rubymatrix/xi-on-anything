/*
 * "Check for updates": the updater (update/xiupdate.h) runs HorizonXI's
 * updates on its worker thread while this screen shows its progress. A
 * check comes first: what is installed, what is pending, the download's
 * size and the card's room. When the player asks, the updates are applied.
 * B cancels, and the next run takes up a cut download or install.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher_app.h"
#include "update/xiupdate.h"

static void log_line(void *user, const char *line)
{
	(void)user;
	xl_logf("%s", line);
}

static const char *phase_text(enum XuPhase p)
{
	switch (p) {
	case XU_CHECK:
		return "Asking HorizonXI for its updates";
	case XU_TRACKERS:
		return "Finding peers";
	case XU_METADATA:
		return "Getting the update's description";
	case XU_DOWNLOAD:
		return "Downloading";
	case XU_VERIFY:
		return "Checking what was downloaded before";
	case XU_EXTRACT:
		return "Installing";
	case XU_DELETE:
		return "Removing old files";
	case XU_DONE:
		return "Done";
	case XU_FAILED:
		return "Failed";
	case XU_CANCELLED:
		return "Cancelled";
	default:
		return "Starting";
	}
}

static void bar(int y, uint64_t done, uint64_t total)
{
	xl_rect(60, y, 520, 18, 9, 0x0A1224FFu);
	if (total) {
		int w = (int)(520.0 * (double)(done > total ? total : done) /
			      (double)total);
		if (w >= 18)
			xl_rect(60, y, w, 18, 9, XL_GOLD);
	}
}

/* A message until A or B. Returns 1 for A. */
static int message(const char *const lines[], int n, const char *hints)
{
	for (;;) {
		uint32_t p = xl_poll();

		xl_frame_begin("Check for updates");
		xl_rect(40, 110, 560, 40 + 30 * n, 10, XL_PANEL);
		for (int i = 0; i < n; ++i)
			xl_text_fit(60, 130 + 30 * i, i ? XL_GREY : XL_WHITE,
				    lines[i], 520, 0);
		xl_frame_end(hints);
		if (p & XI_LI_A)
			return 1;
		if ((p & (XI_LI_B | XI_LI_HOME)) || xl_stop_asked())
			return 0;
	}
}

/*
 * One job to its end, its progress on the screen. B, HOME, a power button or
 * the PC's QUIT cancels it.
 */
static int run_job(const struct XuOptions *o, struct XuProgress *p)
{
	struct XuJob *j = xu_start(o);

	if (!j)
		return xu_run(o, NULL, p);
	int cancelled = 0;

	while (!xu_finished(j)) {
		uint32_t pr = xl_poll();

		if (!cancelled &&
		    ((pr & (XI_LI_B | XI_LI_HOME)) || xl_stop_asked())) {
			xu_cancel(j);
			cancelled = 1;
			xl_logf("[launcher] update cancelled");
		}
		xu_poll(j, p);
		char a[160], b[160];

		xl_frame_begin("Check for updates");
		xl_rect(40, 110, 560, 200, 10, XL_PANEL);
		xl_text(60, 126, XL_WHITE,
			cancelled ? "Cancelling..." : phase_text(p->phase), 0);
		if (o->apply && p->pending)
			snprintf(a, sizeof(a), "Update %d of %d: %s", p->index,
				 p->pending, p->file);
		else
			snprintf(a, sizeof(a), "%s", p->file);
		xl_text_fit(60, 160, XL_GREY, a, 520, 0);
		bar(200, p->done, p->total);
		snprintf(b, sizeof(b), "%llu of %llu MB",
			 (unsigned long long)(p->done >> 20),
			 (unsigned long long)(p->total >> 20));
		if (p->phase == XU_DOWNLOAD || p->phase == XU_METADATA ||
		    p->phase == XU_TRACKERS)
			snprintf(b + strlen(b), sizeof(b) - strlen(b),
				 ", %u KB/s, %d peers (%d known)",
				 (unsigned int)(p->rate >> 10), p->peers,
				 p->peers_known);
		if (p->total || p->peers_known)
			xl_text(60, 232, XL_GREY, b, 0);
		xl_frame_end(
			cancelled ?
				NULL :
				"B: Cancel (it carries on from here next time)");
	}
	xu_poll(j, p);
	return xu_join(j);
}

void xl_update_screen(const struct XiLauncher *l)
{
	/* Drawn twice, so it is on the TV before xl_net_up blocks. */
	for (int i = 0; i < 2; ++i) {
		xl_frame_begin("Check for updates");
		xl_text(60, 200, XL_WHITE, "Starting the network...", 0);
		xl_frame_end(NULL);
	}
	int r = xl_net_up();

	if (r < 0) {
		char e[80];

		snprintf(e, sizeof(e), "The network did not start (%d).", r);
		const char *const lines[] = {
			e, "Check Wii Settings > Internet."
		};

		message(lines, 2, "A / B: Back");
		return;
	}
	struct XuOptions o;

	memset(&o, 0, sizeof(o));
	o.game_dir = l->s.game;
	o.from = getenv("FFXI_WII_UPDATE_FROM");
	o.max_peers = getenv("FFXI_WII_UPDATE_PEERS") ?
			      atoi(getenv("FFXI_WII_UPDATE_PEERS")) :
			      0;
	o.log = log_line;
	struct XuProgress p;

	memset(&p, 0, sizeof(p));
	int rc = run_job(&o, &p);
	char l1[160], l2[160], l3[160];

	if (rc < 0) {
		snprintf(l1, sizeof(l1), "%s",
			 rc == -2 ? "The check was cancelled." :
				    "The check failed.");
		snprintf(l2, sizeof(l2), "%s", p.error);
		const char *const lines[] = { l1, l2 };

		message(lines, p.error[0] ? 2 : 1, "A / B: Back");
		return;
	}
	if (p.pending <= 0) {
		snprintf(l1, sizeof(l1), "The game is up to date (%s).",
			 p.installed_name[0] ? p.installed_name : "?");
		const char *const lines[] = { l1 };

		message(lines, 1, "A / B: Back");
		return;
	}
	snprintf(l1, sizeof(l1), "%d update(s): %s -> %s", p.pending,
		 p.installed_name[0] ? p.installed_name : "?", p.latest_name);
	snprintf(l2, sizeof(l2),
		 "%llu MB to download; %llu MB free on the card",
		 (unsigned long long)(p.need_bytes >> 20),
		 (unsigned long long)(p.free_bytes >> 20));
	snprintf(
		l3, sizeof(l3),
		"Keep the Wii on until it is done (a cut one carries on next time).");
	const char *const ask[] = { l1, l2, l3 };

	if (!message(ask, 3, "A: Download and install    B: Back"))
		return;
	o.apply = 1;
	memset(&p, 0, sizeof(p));
	rc = run_job(&o, &p);
	snprintf(l1, sizeof(l1), "%s",
		 rc == 0  ? "The updates are installed." :
		 rc == -2 ? "Cancelled: it carries on from there next time." :
			    "The update failed.");
	snprintf(l2, sizeof(l2), "Installed: %s",
		 p.installed_name[0] ? p.installed_name : "?");
	const char *const done[] = { l1, p.error[0] ? p.error : l2 };

	message(done, 2, "A / B: Back");
}
