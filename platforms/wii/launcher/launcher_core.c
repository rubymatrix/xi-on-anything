#include "launcher_core.h"
#include "launcher_font.h"

#include <stdio.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* ---- The settings ---- */

static void copy(char *dst, size_t cap, const char *src, size_t n)
{
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = 0;
}

static void set(char *dst, size_t cap, const char *src)
{
	copy(dst, cap, src, strlen(src));
}

void xi_ls_default(struct XiLSettings *s)
{
	memset(s, 0, sizeof(*s));
	s->server = XI_LS_HORIZON;
	s->wide = XI_LW_FOLLOW;
	set(s->game, sizeof(s->game), XI_L_GAME_SD);
}

static int is_on(const char *v)
{
	return !strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "yes") ||
	       !strcmp(v, "true");
}

void xi_ls_parse(struct XiLSettings *s, const char *text)
{
	xi_ls_default(s);
	size_t extra = 0;

	while (text && *text) {
		size_t n = strcspn(text, "\n");
		const char *line = text;

		text += n + (text[n] == '\n');
		size_t len = n;

		while (len && (line[len - 1] == '\r'))
			--len;
		const char *eq = memchr(line, '=', len);

		if (!len || line[0] == '#' || line[0] == ';' || !eq)
			continue;
		size_t kl = (size_t)(eq - line);

		while (kl && line[kl - 1] == ' ')
			--kl;
		char key[32];

		if (kl >= sizeof(key))
			kl = sizeof(key) - 1;
		memcpy(key, line, kl);
		key[kl] = 0;
		const char *v = eq + 1;
		size_t vl = len - (size_t)(v - line);
		char raw[XI_L_PATH], val[XI_L_PATH];

		copy(raw, sizeof(raw), v, vl);
		/* Every value but the password is trimmed. */
		while (vl && *v == ' ') {
			++v;
			--vl;
		}
		while (vl && v[vl - 1] == ' ')
			--vl;
		copy(val, sizeof(val), v, vl);
		if (!strcmp(key, "server"))
			s->server = !strcmp(val, "custom") ? XI_LS_CUSTOM :
							     XI_LS_HORIZON;
		else if (!strcmp(key, "host"))
			set(s->host, sizeof(s->host), val);
		else if (!strcmp(key, "user"))
			set(s->user, sizeof(s->user), val);
		else if (!strcmp(key, "password"))
			set(s->pass, sizeof(s->pass), raw);
		else if (!strcmp(key, "remember_password"))
			s->remember = is_on(val);
		else if (!strcmp(key, "widescreen"))
			s->wide = !strcmp(val, "4:3")  ? XI_LW_43 :
				  !strcmp(val, "16:9") ? XI_LW_169 :
							 XI_LW_FOLLOW;
		else if (!strcmp(key, "game")) {
			if (val[0])
				set(s->game, sizeof(s->game), val);
		} else if (!strcmp(key, "data_dir"))
			set(s->data_dir, sizeof(s->data_dir), val);
		else if (extra + len + 2 <= sizeof(s->extra)) {
			memcpy(s->extra + extra, line, len);
			extra += len;
			s->extra[extra++] = '\n';
			s->extra[extra] = 0;
		}
	}
}

size_t xi_ls_write(const struct XiLSettings *s, char *out, size_t cap)
{
	static const char *const wide[] = { "wii", "4:3", "16:9" };
	size_t n = 0;
#define PUT(...)                                          \
	(n += (size_t)snprintf(out + (n < cap ? n : cap), \
			       n < cap ? cap - n : 0, __VA_ARGS__))
	PUT("# XI on Anything: the launcher's settings (the launcher writes this file; the password only with remember_password=1)\n");
	PUT("server=%s\n", s->server == XI_LS_CUSTOM ? "custom" : "horizonxi");
	PUT("host=%s\n", s->host);
	PUT("user=%s\n", s->user);
	PUT("remember_password=%d\n", s->remember ? 1 : 0);
	if (s->remember && s->pass[0])
		PUT("password=%s\n", s->pass);
	PUT("widescreen=%s\n",
	    wide[s->wide >= 0 && s->wide <= 2 ? s->wide : 0]);
	PUT("game=%s\n", s->game);
	if (s->data_dir[0])
		PUT("data_dir=%s\n", s->data_dir);
	PUT("%s", s->extra);
#undef PUT
	return n;
}

/* name beside the game folder: sd:/xi/FINAL FANTASY XI -> sd:/xi/<name> */
static void sibling(const struct XiLSettings *s, const char *name, char *out,
		    size_t cap)
{
	const char *slash = strrchr(s->game, '/');
	const char *colon = strchr(s->game, ':');

	if (!slash || (colon && slash == colon + 1 && !slash[1])) {
		snprintf(out, cap, "sd:/xi/%s", name);
		return;
	}
	size_t n = (size_t)(slash - s->game) + 1;

	copy(out, cap, s->game, n);
	snprintf(out + strlen(out), cap - strlen(out), "%s", name);
}

void xi_ls_data_dir(const struct XiLSettings *s, char *out, size_t cap)
{
	if (s->data_dir[0])
		set(out, cap, s->data_dir);
	else
		sibling(s, "data", out, cap);
}

void xi_ls_reg_path(const struct XiLSettings *s, char *out, size_t cap)
{
	sibling(s, "wii.reg", out, cap);
}

const char *xi_ls_host(const struct XiLSettings *s)
{
	return s->server == XI_LS_CUSTOM ? s->host : XI_L_HORIZON_HOST;
}

int xi_ls_args(const struct XiLSettings *s, const char *reg_final,
	       const char **argv, int max, char *buf, size_t cap)
{
	char data[XI_L_PATH];

	xi_ls_data_dir(s, data, sizeof(data));
	const char *want[14];
	int k = 0;

	want[k++] = "--game";
	want[k++] = s->game;
	want[k++] = "--data-dir";
	want[k++] = data;
	if (reg_final && reg_final[0]) {
		want[k++] = "--reg-final";
		want[k++] = reg_final;
	}
	if (xi_ls_host(s)[0]) {
		want[k++] = "--server";
		want[k++] = xi_ls_host(s);
	}
	if (s->user[0]) {
		want[k++] = "--user";
		want[k++] = s->user;
	}
	if (s->pass[0]) {
		want[k++] = "--pass";
		want[k++] = s->pass;
	}
	if (s->wide == XI_LW_43 || s->wide == XI_LW_169)
		want[k++] = s->wide == XI_LW_43 ? "FFXI_WII_WIDESCREEN=0" :
						  "FFXI_WII_WIDESCREEN=1";
	if (k > max)
		return -1;
	size_t at = 0;

	for (int i = 0; i < k; ++i) {
		size_t n = strlen(want[i]) + 1;

		if (at + n > cap)
			return -1;
		memcpy(buf + at, want[i], n);
		argv[i] = buf + at;
		at += n;
	}
	return k;
}

int xi_l_own_arg(const char *a)
{
	return !strncmp(a, "FFXI_WII_LAUNCHER=", 18) ||
	       !strncmp(a, "FFXI_WII_UPDATE", 15) ||
	       !strncmp(a, "FFXI_WII_GAME_DOL=", 18);
}

int xi_l_menu_wanted(int argc, char *const *argv)
{
	for (int i = 0; i < argc; ++i)
		if (argv[i] && !strcmp(argv[i], "FFXI_WII_LAUNCHER=0"))
			return 0;
	return 1;
}

int xi_l_game_args(int argc, char *const *in, const struct XiLSettings *s,
		   const char *reg_final, const char **out, int max, char *buf,
		   size_t cap)
{
	int k = 0;

	for (int i = 0; i < argc; ++i) {
		if (!in[i] || !in[i][0] || xi_l_own_arg(in[i]))
			continue;
		if (k >= max)
			return -1;
		out[k++] = in[i];
	}
	int n = xi_ls_args(s, reg_final, out + k, max - k, buf, cap);

	return n < 0 ? -1 : k + n;
}

/* ---- The game's DOL ---- */

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}
static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16),
	p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}
static int inside(uint32_t a, uint32_t n, uint32_t lo, uint32_t hi)
{
	return a >= lo && n <= hi - lo && a - lo <= hi - lo - n;
}
static int overlaps(uint32_t a, uint32_t n, uint32_t b, uint32_t m)
{
	return a < b + m && b < a + n;
}

uint32_t xi_dol_entry(const uint8_t *dol)
{
	return rd32(dol + 0xE0);
}

const char *xi_dol_check(const uint8_t *dol, uint32_t size, uint32_t copy_at)
{
	if (size < 0x100u)
		return "the file is too short for a DOL";
	int any = 0;

	for (int i = 0; i < 19; ++i) {
		uint32_t off = i < 18 ? rd32(dol + 4 * i) : 0,
			 a = i < 18 ? rd32(dol + 0x48 + 4 * i) :
				      rd32(dol + 0xD8),
			 n = i < 18 ? rd32(dol + 0x90 + 4 * i) :
				      rd32(dol + 0xDC);
		if (!n)
			continue;
		if (i < 18 && (off > size || n > size - off))
			return "a section runs past the end of the file";
		if (!(inside(a, n, 0x80003400u, XI_DOL_ARGS_AT) ||
		      inside(a, n, 0x90000000u, 0x93400000u)))
			return "a section is where memory is not, or over the command line";
		if (overlaps(a, n, copy_at, size) ||
		    overlaps(a, n, XI_DOL_GO_AT, XI_DOL_GO_ROOM) ||
		    overlaps(a, n, 0x93370000u, 0x00060000u))
			return "a section is over the copy, go.S or the resident loader's area";
		any |= i < 7;
	}
	uint32_t e = xi_dol_entry(dol);

	if (!any || e < 0x80003400u || e >= XI_DOL_ARGS_AT)
		return "no code, or the entry is not in MEM1";
	return NULL;
}

uint32_t xi_dol_cmdline(char *line, uint32_t cap, int argc,
			const char *const *argv)
{
	uint32_t used = 0;

	for (int i = 0; i < argc; ++i) {
		uint32_t n = (uint32_t)strlen(argv[i]) + 1u;

		if (used + n > cap)
			return 0;
		memcpy(line + used, argv[i], n);
		used += n;
	}
	return used;
}

int xi_dol_put_args(uint8_t *dol, uint32_t size, uint32_t line_at,
		    uint32_t used)
{
	const uint32_t at = xi_dol_entry(dol) + 4u;

	for (int i = 0; i < 18; ++i) {
		uint32_t off = rd32(dol + 4 * i), a = rd32(dol + 0x48 + 4 * i),
			 n = rd32(dol + 0x90 + 4 * i);
		if (!n || at < a || at + 16u > a + n || off > size ||
		    n > size - off)
			continue;
		uint8_t *block = dol + off + (at - a);

		if (rd32(block) != 0x5F617267u) /* '_arg' */
			return 0;
		wr32(block + 4, 0x5F617267u); /* ARGV_MAGIC */
		wr32(block + 8, line_at);
		wr32(block + 12, used);
		return 1;
	}
	return 0;
}

/* ---- The controls ---- */

uint32_t xi_l_buttons(uint32_t w, int classic, float lang, float lmag)
{
	static const struct {
		uint32_t bit, to;
	} map[] = {
		/* The Remote, as wii_pad.h's XI_WM_*. */
		{ 0x0800u, XI_LI_UP },
		{ 0x0400u, XI_LI_DOWN },
		{ 0x0100u, XI_LI_LEFT },
		{ 0x0200u, XI_LI_RIGHT },
		{ 0x0008u, XI_LI_A },
		{ 0x0004u, XI_LI_B },
		{ 0x1000u, XI_LI_PLUS },
		{ 0x0010u, XI_LI_MINUS },
		{ 0x0080u, XI_LI_HOME },
		/* The Classic Controller, as XI_CC_*. */
		{ 0x0001u << 16, XI_LI_UP },
		{ 0x4000u << 16, XI_LI_DOWN },
		{ 0x0002u << 16, XI_LI_LEFT },
		{ 0x8000u << 16, XI_LI_RIGHT },
		{ 0x0010u << 16, XI_LI_A },
		{ 0x0040u << 16, XI_LI_B },
		{ 0x0400u << 16, XI_LI_PLUS },
		{ 0x0020u << 16, XI_LI_PLUS },
		{ 0x1000u << 16, XI_LI_MINUS },
		{ 0x0008u << 16, XI_LI_MINUS },
		{ 0x0800u << 16, XI_LI_HOME },
	};
	uint32_t out = 0;

	if (!classic)
		w &= 0xFFFFu;
	for (size_t i = 0; i < ARRAY_SIZE(map); ++i)
		if (w & map[i].bit)
			out |= map[i].to;
	if (classic && lmag > 0.5f) {
		float a = lang < 0 ? lang + 360.0f : lang;

		out |= a >= 315.0f || a < 45.0f ? XI_LI_UP :
		       a < 135.0f		? XI_LI_RIGHT :
		       a < 225.0f		? XI_LI_DOWN :
						  XI_LI_LEFT;
	}
	return out;
}

uint32_t xi_l_presses(struct XiLRepeat *r, uint32_t held)
{
	uint32_t down = held & ~r->held;
	uint32_t dirs = held & XI_LI_DIRS;

	if (dirs && dirs == (r->held & XI_LI_DIRS)) {
		++r->frames;
		if (r->frames >= XI_LI_REPEAT_FIRST &&
		    (r->frames - XI_LI_REPEAT_FIRST) % XI_LI_REPEAT_NEXT == 0)
			down |= dirs;
	} else
		r->frames = 0;
	r->held = held;
	return down;
}

/* ---- The menu ---- */

const char xi_lk_layouts[3][XI_LK_ROWS][XI_LK_COLS + 1] = {
	{ "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@" },
	{ "1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM_.@" },
	{ "!@#$%^&*()", "~`+=[]{}\\|", ";:'\",<>/?-", "_.@" },
};
const char *const xi_lk_special_names[XI_LK_SPECIALS] = { "Shift",
							  "#+=", "Space",
							  "Delete", "Done" };

static const char *const g_labels[XI_LR_COUNT] = {
	"Play",
	"Server",
	"Server address",
	"Account name",
	"Password",
	"Remember password",
	"Widescreen",
	"Game folder",
	"Check for updates",
	"Exit to the loader",
};

const char *xi_l_row_label(int row)
{
	return row >= 0 && row < XI_LR_COUNT ? g_labels[row] : "";
}

void xi_l_row_value(const struct XiLauncher *l, int row, char *out, size_t cap)
{
	static const char *const wide[] = { "Follow Wii Settings", "Always 4:3",
					    "Always 16:9" };
	const struct XiLSettings *s = &l->s;

	out[0] = 0;
	switch (row) {
	case XI_LR_SERVER:
		set(out, cap,
		    s->server == XI_LS_CUSTOM ? "Custom server" : "HorizonXI");
		break;
	case XI_LR_HOST:
		set(out, cap, xi_ls_host(s)[0] ? xi_ls_host(s) : "(not set)");
		break;
	case XI_LR_USER:
		set(out, cap, s->user[0] ? s->user : "(not set)");
		break;
	case XI_LR_PASS:
		if (s->pass[0]) {
			size_t n = strlen(s->pass);

			n = n > 12 ? 12 : n;
			n = n >= cap ? cap - 1 : n;
			memset(out, '*', n);
			out[n] = 0;
		} else
			set(out, cap,
			    s->remember ? "(not set)" : "(asked at Play)");
		break;
	case XI_LR_REMEMBER:
		set(out, cap, s->remember ? "On" : "Off");
		break;
	case XI_LR_WIDE:
		set(out, cap, wide[s->wide >= 0 && s->wide <= 2 ? s->wide : 0]);
		break;
	case XI_LR_GAME:
		set(out, cap, s->game);
		break;
	case XI_LR_UPDATE:
		set(out, cap, l->have_update ? "" : "Not in this build");
		break;
	}
}

int xi_l_row_enabled(const struct XiLauncher *l, int row)
{
	if (row == XI_LR_HOST)
		return l->s.server == XI_LS_CUSTOM;
	if (row == XI_LR_UPDATE)
		return l->have_update;
	return row >= 0 && row < XI_LR_COUNT;
}

const char *xi_l_field_prompt(int row)
{
	switch (row) {
	case XI_LR_HOST:
		return "The server's address (a host name or an IP address)";
	case XI_LR_USER:
		return "Your account name on the server";
	case XI_LR_PASS:
		return "Your password";
	case XI_LR_GAME:
		return "Where FINAL FANTASY XI is (sd:/... or usb:/...)";
	}
	return "";
}

int xi_l_field_secret(int row)
{
	return row == XI_LR_PASS;
}

int xi_l_menu_hit(int px, int py)
{
	if (px < XI_LM_X0 || px >= XI_LM_X1 || py < XI_LM_TOP - 4)
		return -1;
	int r = (py - (XI_LM_TOP - 4)) / XI_LM_PITCH;

	return r < XI_LR_COUNT ? r : -1;
}

void xi_l_special_rect(int i, int *x, int *w)
{
	*w = XI_LK_COLS * XI_LK_W / XI_LK_SPECIALS;
	*x = XI_LK_X + i * *w;
}

int xi_l_key_hit(int px, int py)
{
	if (px < XI_LK_X || px >= XI_LK_X + XI_LK_COLS * XI_LK_W ||
	    py < XI_LK_Y)
		return -1;
	int r = (py - XI_LK_Y) / XI_LK_H;

	if (r < XI_LK_ROWS)
		return r * XI_LK_COLS + (px - XI_LK_X) / XI_LK_W;
	if (r == XI_LK_ROWS)
		return XI_LK_ROWS * XI_LK_COLS +
		       (px - XI_LK_X) / (XI_LK_COLS * XI_LK_W / XI_LK_SPECIALS);
	return -1;
}

void xi_l_init(struct XiLauncher *l, const struct XiLSettings *s, int have_usb,
	       int have_update)
{
	memset(l, 0, sizeof(*l));
	l->s = *s;
	if (!l->s.game[0])
		set(l->s.game, sizeof(l->s.game), XI_L_GAME_SD);
	l->have_usb = have_usb;
	l->have_update = have_update;
	l->screen = XI_LSCR_MENU;
	l->cursor = XI_LR_PLAY;
}

static char *field(struct XiLauncher *l, int row, int *cap)
{
	switch (row) {
	case XI_LR_HOST:
		*cap = (int)sizeof(l->s.host);
		return l->s.host;
	case XI_LR_USER:
		*cap = (int)sizeof(l->s.user);
		return l->s.user;
	case XI_LR_PASS:
		*cap = (int)sizeof(l->s.pass);
		return l->s.pass;
	case XI_LR_GAME:
		*cap = (int)sizeof(l->s.game);
		return l->s.game;
	}
	*cap = 0;
	return NULL;
}

static void edit(struct XiLauncher *l, int row)
{
	int cap;
	const char *f = field(l, row, &cap);

	l->screen = XI_LSCR_KEYBOARD;
	l->kfield = row;
	l->kmax = cap < (int)sizeof(l->ktext) ? cap : (int)sizeof(l->ktext);
	set(l->ktext, (size_t)l->kmax, f);
	l->krow = 1;
	l->kcol = 0;
	l->klayout = 0;
}

static int play(struct XiLauncher *l)
{
	const struct XiLSettings *s = &l->s;
	int need = s->server == XI_LS_CUSTOM && !s->host[0] ? XI_LR_HOST :
		   !s->user[0]				    ? XI_LR_USER :
		   !s->pass[0]				    ? XI_LR_PASS :
		   !s->game[0]				    ? XI_LR_GAME :
							      -1;
	if (need < 0) {
		l->playing = 0;
		return XI_LA_PLAY;
	}
	l->playing = 1;
	edit(l, need);
	return XI_LA_NONE;
}

static void change(struct XiLauncher *l, int row, int step)
{
	struct XiLSettings *s = &l->s;

	switch (row) {
	case XI_LR_SERVER:
		s->server = s->server == XI_LS_CUSTOM ? XI_LS_HORIZON :
							XI_LS_CUSTOM;
		break;
	case XI_LR_REMEMBER:
		s->remember = !s->remember;
		break;
	case XI_LR_WIDE:
		s->wide = (s->wide + 3 + step) % 3;
		break;
	case XI_LR_GAME: {
		char was[XI_L_PATH];

		set(was, sizeof(was), s->game);
		const char *to, *rest;

		if (!strncmp(was, "sd:/", 4) && l->have_usb) {
			to = "usb:/";
			rest = was + 4;
		} else if (!strncmp(was, "usb:/", 5)) {
			to = "sd:/";
			rest = was + 5;
		} else
			return;
		set(s->game, sizeof(s->game), to);
		copy(s->game + strlen(to), sizeof(s->game) - strlen(to), rest,
		     strlen(rest));
		break;
	}
	default:
		return;
	}
	l->dirty = 1;
}

static int menu(struct XiLauncher *l, uint32_t pressed, int ptr, int px, int py)
{
	if (ptr && (!l->lptr || px - l->lpx > 3 || l->lpx - px > 3 ||
		    py - l->lpy > 3 || l->lpy - py > 3)) {
		int hit = xi_l_menu_hit(px, py);

		if (hit >= 0 && xi_l_row_enabled(l, hit))
			l->cursor = hit;
		l->lpx = px;
		l->lpy = py;
	}
	l->lptr = ptr;
	if (pressed & (XI_LI_UP | XI_LI_DOWN)) {
		int step = pressed & XI_LI_UP ? XI_LR_COUNT - 1 : 1;
		int c = l->cursor;

		do
			c = (c + step) % XI_LR_COUNT;
		while (!xi_l_row_enabled(l, c) && c != l->cursor);
		l->cursor = c;
	}
	if (pressed & (XI_LI_LEFT | XI_LI_RIGHT))
		change(l, l->cursor, pressed & XI_LI_LEFT ? -1 : 1);
	if (!(pressed & XI_LI_A) || !xi_l_row_enabled(l, l->cursor))
		return XI_LA_NONE;
	switch (l->cursor) {
	case XI_LR_PLAY:
		return play(l);
	case XI_LR_HOST:
	case XI_LR_USER:
	case XI_LR_PASS:
	case XI_LR_GAME:
		edit(l, l->cursor);
		return XI_LA_NONE;
	case XI_LR_UPDATE:
		return XI_LA_UPDATE;
	case XI_LR_EXIT:
		return XI_LA_EXIT;
	}
	change(l, l->cursor, 1);
	return XI_LA_NONE;
}

static int commit(struct XiLauncher *l)
{
	int cap;
	char *f = field(l, l->kfield, &cap);
	const char *t = l->ktext;
	size_t n = strlen(t);
	/* Names and paths are trimmed. A password stays as typed. */
	if (l->kfield != XI_LR_PASS) {
		while (*t == ' ') {
			++t;
			--n;
		}
		while (n && t[n - 1] == ' ')
			--n;
	}
	char v[XI_L_PATH];

	copy(v, sizeof(v), t, n);
	if (strcmp(f, v))
		l->dirty = 1;
	set(f, (size_t)cap, v);
	if (l->kfield == XI_LR_GAME && !f[0])
		set(f, (size_t)cap, XI_L_GAME_SD);
	l->screen = XI_LSCR_MENU;
	return l->playing ? play(l) : XI_LA_NONE;
}

static int keyboard(struct XiLauncher *l, uint32_t pressed, int ptr, int px,
		    int py)
{
	if (ptr && (!l->lptr || px - l->lpx > 3 || l->lpx - px > 3 ||
		    py - l->lpy > 3 || l->lpy - py > 3)) {
		int hit = xi_l_key_hit(px, py);

		if (hit >= 0) {
			l->krow = hit / XI_LK_COLS;
			l->kcol = hit % XI_LK_COLS;
		}
		l->lpx = px;
		l->lpy = py;
	}
	l->lptr = ptr;
	int cols = l->krow == XI_LK_ROWS ? XI_LK_SPECIALS : XI_LK_COLS;

	if (pressed & (XI_LI_UP | XI_LI_DOWN)) {
		int was = l->krow;

		l->krow = (l->krow + (pressed & XI_LI_UP ? XI_LK_ROWS : 1)) %
			  (XI_LK_ROWS + 1);
		/* The specials' row is narrower: scale the column. */
		if (was == XI_LK_ROWS)
			l->kcol = l->kcol * XI_LK_COLS / XI_LK_SPECIALS + 1;
		else if (l->krow == XI_LK_ROWS)
			l->kcol = l->kcol * XI_LK_SPECIALS / XI_LK_COLS;
		cols = l->krow == XI_LK_ROWS ? XI_LK_SPECIALS : XI_LK_COLS;
	}
	if (l->kcol >= cols)
		l->kcol = cols - 1;
	if (pressed & XI_LI_LEFT)
		l->kcol = (l->kcol + cols - 1) % cols;
	if (pressed & XI_LI_RIGHT)
		l->kcol = (l->kcol + 1) % cols;
	size_t len = strlen(l->ktext);
	int key = -1;

	if (pressed & XI_LI_A)
		key = l->krow < XI_LK_ROWS ? l->krow * XI_LK_COLS + l->kcol :
					     XI_LK_ROWS * XI_LK_COLS + l->kcol;
	if (pressed & XI_LI_MINUS)
		key = XI_LK_ROWS * XI_LK_COLS + XI_LK_SHIFT;
	if (pressed & XI_LI_PLUS)
		key = XI_LK_ROWS * XI_LK_COLS + XI_LK_DONE;
	if (pressed & XI_LI_B) {
		if (!len) {
			l->screen = XI_LSCR_MENU;
			l->playing = 0;
			return XI_LA_NONE;
		}
		l->ktext[len - 1] = 0;
	}
	if (key < 0)
		return XI_LA_NONE;
	if (key < XI_LK_ROWS * XI_LK_COLS) {
		char c = xi_lk_layouts[l->klayout][key / XI_LK_COLS]
				      [key % XI_LK_COLS];
		if (c && (int)len < l->kmax - 1) {
			l->ktext[len] = c;
			l->ktext[len + 1] = 0;
		}
		return XI_LA_NONE;
	}
	switch (key - XI_LK_ROWS * XI_LK_COLS) {
	case XI_LK_SHIFT:
		l->klayout = l->klayout == 1 ? 0 : 1;
		break;
	case XI_LK_SYMBOLS:
		l->klayout = l->klayout == 2 ? 0 : 2;
		break;
	case XI_LK_SPACE:
		if ((int)len < l->kmax - 1) {
			l->ktext[len] = ' ';
			l->ktext[len + 1] = 0;
		}
		break;
	case XI_LK_DELETE:
		if (len)
			l->ktext[len - 1] = 0;
		break;
	case XI_LK_DONE:
		return commit(l);
	}
	return XI_LA_NONE;
}

int xi_l_step(struct XiLauncher *l, uint32_t pressed, int ptr, int px, int py)
{
	if (pressed & XI_LI_HOME)
		return XI_LA_EXIT;
	return l->screen == XI_LSCR_KEYBOARD ?
		       keyboard(l, pressed, ptr, px, py) :
		       menu(l, pressed, ptr, px, py);
}

/* ---- The font (launcher_font.h) ---- */

static uint32_t be16(const uint8_t *p)
{
	return (uint32_t)p[0] << 8 | p[1];
}

uint32_t xi_lfont_trailer(const uint8_t tail[8], uint32_t file_size)
{
	uint32_t n = (uint32_t)tail[0] << 24 | (uint32_t)tail[1] << 16 |
		     (uint32_t)tail[2] << 8 | tail[3];
	if (memcmp(tail + 4, "XILF", 4) || n < XI_LFONT_HEAD ||
	    file_size < 8u || n > file_size - 8u || n > (256u << 10))
		return 0;
	return n;
}

int xi_lfont_parse(struct XiLFont *f, const uint8_t *bin, size_t n)
{
	const size_t recs =
		XI_LFONT_HEAD + (size_t)(XI_LFONT_COUNT + 2) * XI_LFONT_REC;
	if (n < recs || memcmp(bin, "XILF", 4) || bin[4] != 1 ||
	    bin[7] != XI_LFONT_COUNT + 2)
		return 0;
	memset(f, 0, sizeof(*f));
	f->ascent = bin[5];
	f->descent = bin[6];
	f->atlas_w = (int)be16(bin + 8);
	f->atlas_h = (int)be16(bin + 10);
	if (f->atlas_w <= 0 || f->atlas_w > 1024 || f->atlas_w % 8 ||
	    f->atlas_h <= 0 || f->atlas_h > 1024 || f->atlas_h % 8)
		return 0;
	f->code = bin + recs;
	f->code_bytes = (uint32_t)(n - recs);
	for (int i = 0; i < XI_LFONT_COUNT + 2; ++i) {
		const uint8_t *r = bin + XI_LFONT_HEAD + i * XI_LFONT_REC;
		struct XiLGlyph *g = &f->glyphs[i];

		g->code = (uint16_t)be16(r), g->x = r[2], g->y = r[3],
		g->w = r[4], g->h = r[5];
		g->left = (int8_t)r[6], g->top = (int8_t)r[7],
		g->advance = r[8];
		if (g->x + g->w > f->atlas_w || g->y + g->h > f->atlas_h ||
		    g->code / 2u > f->code_bytes)
			return 0;
	}
	return 1;
}

int xi_lfont_glyph(const struct XiLFont *f, int i,
		   void (*put)(void *user, int x, int y, unsigned int v),
		   void *user)
{
	const struct XiLGlyph *g = &f->glyphs[i];
	uint32_t nib = g->code, n = (uint32_t)g->w * g->h, t = 0,
		 end = f->code_bytes * 2u;
#define NIB(k) ((f->code[(k) >> 1] >> (((k) & 1u) ? 0 : 4)) & 15u)
	while (t < n) {
		if (nib >= end)
			return 0;
		unsigned int v = NIB(nib), run = 1;
		++nib;
		if (!v) {
			if (nib >= end)
				return 0;
			run = NIB(nib) + 1u;
			++nib;
			/* A run past the glyph's end is bad but harmless. */
			t += run;
			continue;
		}
		put(user, g->x + (int)(t % g->w), g->y + (int)(t / g->w), v);
		++t;
	}
#undef NIB
	return 1;
}
