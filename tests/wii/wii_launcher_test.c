/*
 * The Wii launcher's logic (platforms/wii/launcher/launcher_core.c) on the
 * host: settings.ini read and written (the password only when remembered, the
 * updater's keys kept), the game's arguments, when the launcher shows, the
 * controls, and the menu and its keyboard driven by presses.
 *
 * Build it with -Iplatforms/wii/launcher and
 * platforms/wii/launcher/launcher_core.c, and run it from the tree's root.
 */
#include "launcher_core.h"
#include "launcher_font.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c)                                                           \
	do {                                                               \
		++g_checks;                                                \
		if (!(c)) {                                                \
			++g_fail;                                          \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, \
				#c);                                       \
		}                                                          \
	} while (0)
#define STREQ(a, b) CHECK(!strcmp((a), (b)))

static void settings(void)
{
	struct XiLSettings s;

	xi_ls_default(&s);
	CHECK(s.server == XI_LS_HORIZON && !s.remember &&
	      s.wide == XI_LW_FOLLOW);
	STREQ(s.game, "sd:/xi/FINAL FANTASY XI");
	STREQ(xi_ls_host(&s), "play.horizonxi.com");

	xi_ls_parse(
		&s,
		"# a comment\r\nserver = custom\r\nhost= my.server.net\x20\nuser=Shantotto\npassword= pa ss\x20\n"
		"remember_password=1\nwidescreen=16:9\ngame=usb:/xi/FINAL FANTASY XI\nupdate_channel=stable\n"
		"; another\nnot a line\nupdate_seen=3\n");
	CHECK(s.server == XI_LS_CUSTOM && s.remember && s.wide == XI_LW_169);
	STREQ(s.host, "my.server.net");
	STREQ(xi_ls_host(&s), "my.server.net");
	STREQ(s.user, "Shantotto");
	STREQ(s.pass, " pa ss "); /* (as typed: not trimmed) */
	STREQ(s.game, "usb:/xi/FINAL FANTASY XI");
	STREQ(s.extra, "update_channel=stable\nupdate_seen=3\n");

	/* written and read back: the same */
	char text[2048];
	size_t n = xi_ls_write(&s, text, sizeof(text));

	CHECK(n == strlen(text) && n < sizeof(text));
	CHECK(strstr(text, "password= pa ss\x20\n") != NULL);
	CHECK(strstr(text, "update_channel=stable\nupdate_seen=3\n") != NULL);
	struct XiLSettings r;

	xi_ls_parse(&r, text);
	CHECK(!memcmp(&r, &s, sizeof(r)) ||
	      (r.server == s.server && r.remember == s.remember &&
	       r.wide == s.wide && !strcmp(r.host, s.host) &&
	       !strcmp(r.user, s.user) && !strcmp(r.pass, s.pass) &&
	       !strcmp(r.game, s.game) && !strcmp(r.extra, s.extra)));

	/* "Remember password" off: never on the card */
	s.remember = 0;
	xi_ls_write(&s, text, sizeof(text));
	CHECK(strstr(text, "password=") == NULL ||
	      strstr(text, "remember_password=0") != NULL);
	CHECK(strstr(text, "\npassword") == NULL);
	CHECK(strstr(text, "pa ss") == NULL);
	xi_ls_parse(&r, text);
	STREQ(r.pass, "");
	CHECK(r.remember == 0);

	/* a too-small buffer: the length it needs, cut */
	char small[16];
	size_t need = xi_ls_write(&s, small, sizeof(small));

	CHECK(need == strlen(text) && strlen(small) == sizeof(small) - 1);
	CHECK(xi_ls_write(&s, NULL, 0) == need);

	/* widescreen and defaults by value */
	xi_ls_parse(&r, "widescreen=4:3\nserver=horizonxi\ngame=\n");
	CHECK(r.wide == XI_LW_43 && r.server == XI_LS_HORIZON);
	STREQ(r.game, "sd:/xi/FINAL FANTASY XI");
	xi_ls_parse(&r, "widescreen=wii\nserver=whatever\n");
	CHECK(r.wide == XI_LW_FOLLOW && r.server == XI_LS_HORIZON);
	xi_ls_parse(&r, NULL);
	CHECK(r.server == XI_LS_HORIZON && !r.extra[0]);

	/* the data folder */
	char d[XI_L_PATH];

	xi_ls_default(&r);
	xi_ls_data_dir(&r, d, sizeof(d));
	STREQ(d, "sd:/xi/data");
	snprintf(r.game, sizeof(r.game), "usb:/games/FFXI");
	xi_ls_data_dir(&r, d, sizeof(d));
	STREQ(d, "usb:/games/data");
	snprintf(r.game, sizeof(r.game), "sd:/");
	xi_ls_data_dir(&r, d, sizeof(d));
	STREQ(d, "sd:/xi/data");
	snprintf(r.data_dir, sizeof(r.data_dir), "sd:/mine");
	xi_ls_data_dir(&r, d, sizeof(d));
	STREQ(d, "sd:/mine");
}

static void args(void)
{
	struct XiLSettings s;

	xi_ls_default(&s);
	snprintf(s.user, sizeof(s.user), "Ayame");
	snprintf(s.pass, sizeof(s.pass), "secret");
	const char *argv[16];
	char buf[512];
	int n = xi_ls_args(&s, NULL, argv, 16, buf, sizeof(buf));

	CHECK(n == 10);
	static const char *const want[] = {
		"--game",     "sd:/xi/FINAL FANTASY XI",
		"--data-dir", "sd:/xi/data",
		"--server",   "play.horizonxi.com",
		"--user",     "Ayame",
		"--pass",     "secret"
	};
	for (int i = 0; i < 10 && i < n; ++i)
		STREQ(argv[i], want[i]);
	s.wide = XI_LW_43;
	n = xi_ls_args(&s, NULL, argv, 16, buf, sizeof(buf));
	CHECK(n == 11 && !strcmp(argv[10], "FFXI_WII_WIDESCREEN=0"));
	s.wide = XI_LW_169;
	s.server = XI_LS_CUSTOM;
	snprintf(s.host, sizeof(s.host), "10.0.0.2");
	n = xi_ls_args(&s, NULL, argv, 16, buf, sizeof(buf));
	CHECK(n == 11 && !strcmp(argv[10], "FFXI_WII_WIDESCREEN=1") &&
	      !strcmp(argv[5], "10.0.0.2"));
	CHECK(xi_ls_args(&s, NULL, argv, 4, buf, sizeof(buf)) == -1);
	CHECK(xi_ls_args(&s, NULL, argv, 16, buf, 20) == -1);

	/*
	 * the game's: the launcher's own passed on (but its own switches), then
	 * the settings'
	 */
	static char *const net[] = {
		"net=10.0.0.1:7777",	 "run=c400",
		"FFXI_WII_LAUNCHER=1",	 "FFXI_WII_TIMEOUT=300",
		"FFXI_WII_UPDATE=check", "FFXI_WII_UPDATE_FROM=2.0.2"
	};
	xi_ls_default(&s);
	snprintf(s.user, sizeof(s.user), "Ayame");
	n = xi_l_game_args(6, net, &s, NULL, argv, 16, buf, sizeof(buf));
	CHECK(n == 3 + 8);
	STREQ(argv[0], "net=10.0.0.1:7777");
	STREQ(argv[1], "run=c400");
	STREQ(argv[2], "FFXI_WII_TIMEOUT=300");
	STREQ(argv[3], "--game");
	STREQ(argv[10], "Ayame");
	CHECK(xi_l_game_args(6, net, &s, NULL, argv, 5, buf, sizeof(buf)) ==
	      -1);
	CHECK(xi_l_game_args(0, net, &s, NULL, argv, 16, buf, sizeof(buf)) ==
	      8);
	/*
	 * the Wii's game settings: beside the game folder, after --data-dir,
	 * when given
	 */
	char reg[XI_L_PATH];

	xi_ls_reg_path(&s, reg, sizeof(reg));
	STREQ(reg, "sd:/xi/wii.reg");
	n = xi_l_game_args(2, net, &s, reg, argv, 16, buf, sizeof(buf));
	CHECK(n == 2 + 10);
	STREQ(argv[5], "sd:/xi/data");
	STREQ(argv[6], "--reg-final");
	STREQ(argv[7], "sd:/xi/wii.reg");
	STREQ(argv[8], "--server");
	snprintf(s.game, sizeof(s.game), "usb:/games/FFXI");
	snprintf(s.data_dir, sizeof(s.data_dir), "sd:/mine");
	xi_ls_reg_path(&s, reg, sizeof(reg));
	STREQ(reg,
	      /* (the game folder's parent, whatever data_dir says) */
	      "usb:/games/wii.reg");
	snprintf(s.game, sizeof(s.game), "sd:/");
	xi_ls_reg_path(&s, reg, sizeof(reg));
	STREQ(reg, "sd:/xi/wii.reg");
	CHECK(xi_l_own_arg("FFXI_WII_UPDATE_PEERS=4") &&
	      xi_l_own_arg("FFXI_WII_LAUNCHER=0") && !xi_l_own_arg("--game"));
	CHECK(xi_l_own_arg("FFXI_WII_GAME_DOL=sd:/x.dol") &&
	      !xi_l_own_arg("FFXI_WII_TIMEOUT=0"));
	static char *const off[] = { "net=x:1", "FFXI_WII_LAUNCHER=0" };

	CHECK(xi_l_menu_wanted(0, off) == 1 && xi_l_menu_wanted(1, off) == 1 &&
	      xi_l_menu_wanted(2, off) == 0);
}

/*
 * a DOL as devkitPPC makes one: a text section with libogc's crt0 argument
 * block after the entry's first word
 */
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

static void dol_image(void)
{
	static uint8_t d[0x400];

	memset(d, 0, sizeof(d));
	/* text 0 */
	wr32(d + 0x00, 0x100);
	wr32(d + 0x48, 0x80004000u);
	wr32(d + 0x90, 0x200);
	/* data 0 */
	wr32(d + 0x1C, 0x300);
	wr32(d + 0x64, 0x80100000u);
	wr32(d + 0xAC, 0x100);
	/* bss */
	wr32(d + 0xD8, 0x80200000u);
	wr32(d + 0xDC, 0x1000);
	wr32(d + 0xE0, 0x80004000u); /* entry */
	wr32(d + 0x104, 0x5F617267u); /* '_arg' at entry + 4 */
	const uint32_t copy = 0x90100000u;

	CHECK(xi_dol_check(d, sizeof(d), copy) == NULL);
	CHECK(xi_dol_entry(d) == 0x80004000u);
	/* the command line, as the Homebrew Channel gives it */
	static const char *const av[] = {
		"sd:/apps/xi-on-anything/xi-on-anything.dol", "--game",
		"sd:/xi/FINAL FANTASY XI"
	};
	char line[256];
	uint32_t used = xi_dol_cmdline(line, sizeof(line), 3, av);

	CHECK(used == strlen(av[0]) + strlen(av[1]) + strlen(av[2]) + 3);
	CHECK(!memcmp(line + strlen(av[0]) + 1,
		      "--game\0sd:/xi/FINAL FANTASY XI\0",
		      strlen(av[1]) + strlen(av[2]) + 2));
	CHECK(xi_dol_cmdline(line, 20, 3, av) == 0);
	CHECK(xi_dol_put_args(d, sizeof(d), XI_DOL_ARGS_AT, used) == 1);
	CHECK(rd32(d + 0x104) == 0x5F617267u &&
	      rd32(d + 0x108) == 0x5F617267u &&
	      rd32(d + 0x10C) == XI_DOL_ARGS_AT && rd32(d + 0x110) == used);
	/* no argument block: refused */
	wr32(d + 0x104, 0);
	CHECK(xi_dol_put_args(d, sizeof(d), XI_DOL_ARGS_AT, used) == 0);
	/* sections where they cannot go */
	CHECK(xi_dol_check(d, 0x380, copy) != NULL); /* (past the file's end) */
	wr32(d + 0xD8,
	     0x817E0000u - 0x800); /* (the bss over the command line) */
	CHECK(xi_dol_check(d, sizeof(d), copy) != NULL);
	wr32(d + 0xD8, 0x80200000u);
	wr32(d + 0x64, 0x93380000u); /* (over the resident loader's area) */
	CHECK(xi_dol_check(d, sizeof(d), copy) != NULL);
	wr32(d + 0x64, 0x90100100u); /* (over the copy) */
	CHECK(xi_dol_check(d, sizeof(d), copy) != NULL);
	wr32(d + 0x64, 0x80001000u); /* (over the low memory and the stub) */
	CHECK(xi_dol_check(d, sizeof(d), copy) != NULL);
	wr32(d + 0x64, 0x80100000u);
	wr32(d + 0xE0, 0x90000000u); /* (the entry outside MEM1) */
	CHECK(xi_dol_check(d, sizeof(d), copy) != NULL);
	CHECK(xi_dol_check(d, 0x80, copy) != NULL);
}

static void controls(void)
{
	/* the Remote's and the Classic's buttons */
	CHECK(xi_l_buttons(0x0800u, 0, 0, 0) == XI_LI_UP);
	CHECK(xi_l_buttons(0x0008u | 0x0004u, 0, 0, 0) == (XI_LI_A | XI_LI_B));
	CHECK(xi_l_buttons(0x0080u, 0, 0, 0) == XI_LI_HOME);
	CHECK(xi_l_buttons(0x1000u | 0x0010u, 0, 0, 0) ==
	      (XI_LI_PLUS | XI_LI_MINUS));
	CHECK(xi_l_buttons(0x0010u << 16, 1, 0, 0) == XI_LI_A);
	CHECK(xi_l_buttons(0x0010u << 16, 0, 0, 0) ==
	      0); /* (no Classic: its half ignored) */
	CHECK(xi_l_buttons(0x4000u << 16, 1, 0, 0) == XI_LI_DOWN);
	CHECK(xi_l_buttons(0x0008u << 16, 1, 0, 0) == XI_LI_MINUS);
	CHECK(xi_l_buttons(0x0020u << 16, 1, 0, 0) == XI_LI_PLUS);
	CHECK(xi_l_buttons(0x0800u << 16, 1, 0, 0) == XI_LI_HOME);
	/* the left stick */
	CHECK(xi_l_buttons(0, 1, 0.0f, 0.9f) == XI_LI_UP);
	CHECK(xi_l_buttons(0, 1, 90.0f, 0.9f) == XI_LI_RIGHT);
	CHECK(xi_l_buttons(0, 1, 180.0f, 0.9f) == XI_LI_DOWN);
	CHECK(xi_l_buttons(0, 1, 270.0f, 0.9f) == XI_LI_LEFT);
	CHECK(xi_l_buttons(0, 1, 350.0f, 0.9f) == XI_LI_UP);
	CHECK(xi_l_buttons(0, 1, 90.0f, 0.3f) == 0);
	/* presses and the repeat */
	struct XiLRepeat r = { 0, 0 };

	CHECK(xi_l_presses(&r, XI_LI_A) == XI_LI_A);
	CHECK(xi_l_presses(&r, XI_LI_A) == 0);
	CHECK(xi_l_presses(&r, 0) == 0);
	CHECK(xi_l_presses(&r, XI_LI_DOWN) == XI_LI_DOWN);
	int repeats = 0;

	for (int f = 1; f <= XI_LI_REPEAT_FIRST + 2 * XI_LI_REPEAT_NEXT; ++f)
		repeats += xi_l_presses(&r, XI_LI_DOWN) == XI_LI_DOWN;
	CHECK(repeats == 3);
	CHECK(xi_l_presses(&r, XI_LI_DOWN | XI_LI_B) == XI_LI_B);
}

/* the keyboard's key for a character in a layout (-1: not in it) */
static int key_of(int layout, char c)
{
	for (int r = 0; r < XI_LK_ROWS; ++r)
		for (int k = 0; k < XI_LK_COLS; ++k)
			if (xi_lk_layouts[layout][r][k] == c)
				return r * XI_LK_COLS + k;
	return -1;
}

/*
 * types s with the D-pad from wherever the cursor is, as a player would: moves
 * to the key, A
 */
static void type(struct XiLauncher *l, const char *s)
{
	for (; *s; ++s) {
		int lay = l->klayout,
		    key = XI_LK_ROWS * XI_LK_COLS + XI_LK_SPACE;
		if (*s != ' ') {
			key = -1;
			for (int i = 0; i < 3 && key < 0; ++i) {
				key = key_of(i, *s);
				if (key >= 0)
					lay = i;
			}
			CHECK(key >= 0);
			if (key < 0)
				return;
		}
		/* Shift and #+= on the special row */
		while (l->klayout != lay) {
			int want = lay == 2 || l->klayout == 2 ? XI_LK_SYMBOLS :
								 XI_LK_SHIFT;
			while (l->krow != XI_LK_ROWS)
				xi_l_step(l, XI_LI_DOWN, 0, 0, 0);
			while (l->kcol != want)
				xi_l_step(l, XI_LI_RIGHT, 0, 0, 0);
			xi_l_step(l, XI_LI_A, 0, 0, 0);
		}
		int row = key / XI_LK_COLS, col = key % XI_LK_COLS;

		if (row == XI_LK_ROWS)
			col = key - XI_LK_ROWS * XI_LK_COLS;
		while (l->krow != row)
			xi_l_step(l, XI_LI_DOWN, 0, 0, 0);
		while (l->kcol != col)
			xi_l_step(l, XI_LI_RIGHT, 0, 0, 0);
		xi_l_step(l, XI_LI_A, 0, 0, 0);
	}
}

static void go(struct XiLauncher *l, int row)
{
	while (l->cursor != row)
		CHECK(xi_l_step(l, XI_LI_DOWN, 0, 0, 0) == XI_LA_NONE);
}

static void menu(void)
{
	struct XiLSettings s;
	struct XiLauncher l;

	xi_ls_default(&s);
	xi_l_init(&l, &s, 0, 0);
	CHECK(l.cursor == XI_LR_PLAY && l.screen == XI_LSCR_MENU);
	/* HorizonXI: the address row and the updater's are skipped */
	CHECK(xi_l_step(&l, XI_LI_DOWN, 0, 0, 0) == XI_LA_NONE &&
	      l.cursor == XI_LR_SERVER);
	xi_l_step(&l, XI_LI_DOWN, 0, 0, 0);
	CHECK(l.cursor == XI_LR_USER);
	CHECK(!xi_l_row_enabled(&l, XI_LR_HOST) &&
	      !xi_l_row_enabled(&l, XI_LR_UPDATE));
	char v[XI_L_PATH];

	xi_l_row_value(&l, XI_LR_UPDATE, v, sizeof(v));
	STREQ(v, "Not in this build");
	xi_l_row_value(&l, XI_LR_PASS, v, sizeof(v));
	STREQ(v, "(asked at Play)");
	go(&l, XI_LR_EXIT);
	CHECK(xi_l_step(&l, XI_LI_DOWN, 0, 0, 0) == XI_LA_NONE &&
	      l.cursor == XI_LR_PLAY); /* (wraps) */
	CHECK(xi_l_step(&l, XI_LI_UP, 0, 0, 0) == XI_LA_NONE &&
	      l.cursor == XI_LR_EXIT);

	/*
	 * Play with nothing set: the account, then the password, asked; then
	 * Play
	 */
	xi_l_step(&l, XI_LI_DOWN, 0, 0, 0);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_NONE);
	CHECK(l.screen == XI_LSCR_KEYBOARD && l.kfield == XI_LR_USER &&
	      l.playing);
	type(&l, "Lion");
	STREQ(l.ktext, "Lion");
	CHECK(xi_l_step(&l, XI_LI_PLUS, 0, 0, 0) == XI_LA_NONE);
	STREQ(l.s.user, "Lion");
	CHECK(l.screen == XI_LSCR_KEYBOARD && l.kfield == XI_LR_PASS);
	type(&l, "Pa$s w0rd!");
	STREQ(l.ktext, "Pa$s w0rd!");
	xi_l_step(&l, XI_LI_B, 0, 0, 0); /* (B deletes) */
	STREQ(l.ktext, "Pa$s w0rd");
	/* Done on the special row */
	while (l.krow != XI_LK_ROWS)
		xi_l_step(&l, XI_LI_UP, 0, 0, 0);
	while (l.kcol != XI_LK_DONE)
		xi_l_step(&l, XI_LI_LEFT, 0, 0, 0);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_PLAY);
	STREQ(l.s.pass, "Pa$s w0rd");
	CHECK(l.screen == XI_LSCR_MENU && !l.playing && l.dirty);
	/* the password not written: Remember is off */
	char text[2048];

	xi_ls_write(&l.s, text, sizeof(text));
	CHECK(!strstr(text, "w0rd") && strstr(text, "user=Lion\n"));
	/* Remember on: written */
	go(&l, XI_LR_REMEMBER);
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	CHECK(l.s.remember);
	xi_ls_write(&l.s, text, sizeof(text));
	CHECK(strstr(text, "password=Pa$s w0rd\n") != NULL);

	/* the keyboard cancelled with B on an empty line: nothing changes */
	go(&l, XI_LR_USER);
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	CHECK(l.screen == XI_LSCR_KEYBOARD && !l.playing);
	for (int i = 0; i < 5; ++i)
		xi_l_step(&l, XI_LI_B, 0, 0, 0);
	CHECK(l.screen == XI_LSCR_MENU);
	STREQ(l.s.user, "Lion");

	/* the server: custom wants an address at Play */
	go(&l, XI_LR_SERVER);
	xi_l_step(&l, XI_LI_RIGHT, 0, 0, 0);
	CHECK(l.s.server == XI_LS_CUSTOM && xi_l_row_enabled(&l, XI_LR_HOST));
	go(&l, XI_LR_PLAY);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_NONE &&
	      l.kfield == XI_LR_HOST);
	type(&l, " lsb.example.org ");
	CHECK(xi_l_step(&l, XI_LI_PLUS, 0, 0, 0) == XI_LA_PLAY);
	STREQ(l.s.host, "lsb.example.org"); /* (trimmed) */

	/* widescreen cycles both ways */
	go(&l, XI_LR_WIDE);
	xi_l_step(&l, XI_LI_RIGHT, 0, 0, 0);
	CHECK(l.s.wide == XI_LW_43);
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	CHECK(l.s.wide == XI_LW_169);
	xi_l_step(&l, XI_LI_RIGHT, 0, 0, 0);
	CHECK(l.s.wide == XI_LW_FOLLOW);
	xi_l_step(&l, XI_LI_LEFT, 0, 0, 0);
	CHECK(l.s.wide == XI_LW_169);

	/* the game folder: sd: and usb: only when usb: is mounted */
	go(&l, XI_LR_GAME);
	xi_l_step(&l, XI_LI_RIGHT, 0, 0, 0);
	STREQ(l.s.game, "sd:/xi/FINAL FANTASY XI");
	l.have_usb = 1;
	xi_l_step(&l, XI_LI_RIGHT, 0, 0, 0);
	STREQ(l.s.game, "usb:/xi/FINAL FANTASY XI");
	xi_l_step(&l, XI_LI_LEFT, 0, 0, 0);
	STREQ(l.s.game, "sd:/xi/FINAL FANTASY XI");
	/* edited: an empty folder goes back to the default */
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	while (l.ktext[0])
		xi_l_step(&l, XI_LI_B, 0, 0, 0);
	CHECK(l.screen == XI_LSCR_KEYBOARD);
	xi_l_step(&l, XI_LI_PLUS, 0, 0, 0);
	STREQ(l.s.game, "sd:/xi/FINAL FANTASY XI");

	/* the keyboard's limit: the field's size */
	go(&l, XI_LR_USER);
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	for (int i = 0; i < 100; ++i)
		xi_l_step(&l, XI_LI_A, 0, 0, 0);
	CHECK((int)strlen(l.ktext) == XI_L_NAME - 1);
	xi_l_step(&l, XI_LI_PLUS, 0, 0, 0);
	CHECK(strlen(l.s.user) == XI_L_NAME - 1);

	/* the pointer: rows and keys under it */
	CHECK(xi_l_menu_hit(XI_LM_X0 + 10, XI_LM_TOP + 2) == XI_LR_PLAY);
	CHECK(xi_l_menu_hit(XI_LM_X0 + 10,
			    XI_LM_TOP + XI_LR_WIDE * XI_LM_PITCH + 5) ==
	      XI_LR_WIDE);
	CHECK(xi_l_menu_hit(10, XI_LM_TOP + 2) == -1);
	CHECK(xi_l_menu_hit(XI_LM_X0 + 10,
			    XI_LM_TOP + XI_LR_COUNT * XI_LM_PITCH + 10) == -1);
	CHECK(xi_l_key_hit(XI_LK_X + 1, XI_LK_Y + 1) == 0);
	CHECK(xi_l_key_hit(XI_LK_X + 3 * XI_LK_W + 1,
			   XI_LK_Y + 2 * XI_LK_H + 1) == 23);
	int sx, sw;

	xi_l_special_rect(XI_LK_DONE, &sx, &sw);
	CHECK(xi_l_key_hit(sx + 1, XI_LK_Y + XI_LK_ROWS * XI_LK_H + 1) ==
	      XI_LK_ROWS * XI_LK_COLS + XI_LK_DONE);
	/* pointed and A: that row */
	l.cursor = XI_LR_PLAY;
	l.lptr = 0;
	CHECK(xi_l_step(&l, 0, 1, XI_LM_X0 + 10,
			XI_LM_TOP + XI_LR_EXIT * XI_LM_PITCH + 5) ==
	      XI_LA_NONE);
	CHECK(l.cursor == XI_LR_EXIT);
	/*
	 * the pointer held still does not take the cursor back from the D-pad
	 */
	xi_l_step(&l, XI_LI_UP, 1, XI_LM_X0 + 10,
		  XI_LM_TOP + XI_LR_EXIT * XI_LM_PITCH + 5);
	CHECK(l.cursor == XI_LR_GAME);
	CHECK(xi_l_step(&l, 0, 1, XI_LM_X0 + 11,
			XI_LM_TOP + XI_LR_EXIT * XI_LM_PITCH + 5) ==
	      XI_LA_NONE);
	CHECK(l.cursor == XI_LR_GAME);
	CHECK(xi_l_step(&l, XI_LI_A, 1, XI_LM_X0 + 10,
			XI_LM_TOP + XI_LR_EXIT * XI_LM_PITCH + 25) ==
	      XI_LA_EXIT);
	/* the pointer on a disabled row leaves the cursor */
	l.s.server = XI_LS_HORIZON;
	l.lptr = 0;
	xi_l_step(&l, 0, 1, XI_LM_X0 + 10,
		  XI_LM_TOP + XI_LR_HOST * XI_LM_PITCH + 5);
	CHECK(l.cursor == XI_LR_EXIT);
	/* typed with the pointer */
	l.cursor = XI_LR_USER;
	xi_l_step(&l, XI_LI_A, 0, 0, 0);
	while (l.ktext[0])
		xi_l_step(&l, XI_LI_B, 0, 0, 0);
	l.lptr = 0;
	int q = key_of(0, 'q');

	xi_l_step(&l, XI_LI_A, 1, XI_LK_X + (q % XI_LK_COLS) * XI_LK_W + 10,
		  XI_LK_Y + (q / XI_LK_COLS) * XI_LK_H + 10);
	STREQ(l.ktext, "q");

	/* HOME: out, from anywhere */
	CHECK(xi_l_step(&l, XI_LI_HOME, 0, 0, 0) == XI_LA_EXIT);

	/* the updater's row, when it is linked */
	xi_l_init(&l, &s, 0, 1);
	go(&l, XI_LR_UPDATE);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_UPDATE);
	go(&l, XI_LR_EXIT);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_EXIT);
	/* everything set: Play at once */
	snprintf(s.user, sizeof(s.user), "u");
	snprintf(s.pass, sizeof(s.pass), "p");
	xi_l_init(&l, &s, 0, 0);
	CHECK(xi_l_step(&l, XI_LI_A, 0, 0, 0) == XI_LA_PLAY && !l.dirty);
}

/*
 * the font as the DOL carries it (font.bin, launcher_font.h):
 * parsed, every glyph decoded inside its cell
 */
static int g_atlas_w, g_atlas_h, g_cx, g_cy, g_cw, g_ch, g_outside, g_texels;
static unsigned char g_atlas[1024 * 256];
static void put(void *user, int x, int y, unsigned int v)
{
	(void)user;
	++g_texels;
	if (x < g_cx || x >= g_cx + g_cw || y < g_cy || y >= g_cy + g_ch ||
	    v < 1 || v > 15)
		++g_outside;
	else if (g_atlas[y * g_atlas_w + x]++)
		++g_outside; /* (a texel twice: two glyphs' cells overlap) */
}

static void font_atlas(void)
{
	FILE *f = fopen("platforms/wii/launcher/font.bin", "rb");

	CHECK(f != NULL);
	if (!f)
		return;
	static uint8_t bin[64 << 10];
	size_t n = fread(bin, 1, sizeof(bin), f);

	fclose(f);
	static struct XiLFont lf;

	CHECK(xi_lfont_parse(&lf, bin, n) == 1);
	CHECK(lf.ascent > 10 && lf.atlas_w == 256 && lf.atlas_h % 8 == 0);
	g_atlas_w = lf.atlas_w;
	g_atlas_h = lf.atlas_h;
	CHECK(g_atlas_w * g_atlas_h <= (int)sizeof(g_atlas));
	for (int i = 0; i < XI_LFONT_COUNT + 2; ++i) {
		const struct XiLGlyph *g = &lf.glyphs[i];

		g_cx = g->x;
		g_cy = g->y;
		g_cw = g->w;
		g_ch = g->h;
		CHECK(xi_lfont_glyph(&lf, i, put, NULL) == 1);
	}
	CHECK(g_outside == 0 && g_texels > 5000);
	CHECK(lf.glyphs['A' - XI_LFONT_FIRST].advance > 8 &&
	      lf.glyphs[0].w == 0); /* (the space: no texels) */
	CHECK(lf.glyphs[XI_LFONT_DISC].w == 16 &&
	      lf.glyphs[XI_LFONT_BLOCK].w == 4);
	/* cut short, or another format: refused */
	CHECK(xi_lfont_parse(&lf, bin, 100) == 0);
	bin[4] = 2;
	CHECK(xi_lfont_parse(&lf, bin, n) == 0);
	bin[4] = 1;
	struct XiLFont cut;
	int ok = xi_lfont_parse(&cut, bin, n - 2000), bad = 0;

	for (int i = 0; ok && i < XI_LFONT_COUNT + 2; ++i)
		bad += xi_lfont_glyph(&cut, i, put, NULL) == 0;
	CHECK(!ok ||
	      /*
	       * (refused, or codes past the bytes stop there, not read beyond
	       * them)
	       */
	      bad > 0);
	/* the DOL's trailer */
	uint8_t tail[8] = { (uint8_t)(n >> 24),
			    (uint8_t)(n >> 16),
			    (uint8_t)(n >> 8),
			    (uint8_t)n,
			    'X',
			    'I',
			    'L',
			    'F' };
	CHECK(xi_lfont_trailer(tail, (uint32_t)(n + 8 + 1000000)) == n);
	CHECK(xi_lfont_trailer(tail, (uint32_t)n) ==
	      0); /* (longer than the file) */
	tail[7] = 'G';
	CHECK(xi_lfont_trailer(tail, (uint32_t)(n + 8 + 1000000)) == 0);
}

int main(void)
{
	font_atlas();
	settings();
	args();
	dol_image();
	controls();
	menu();
	printf("launcher-test: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail != 0;
}
