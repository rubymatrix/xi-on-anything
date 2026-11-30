/*
 * The Wii's 16:9 picture: whether the game draws for a wide screen, decided
 * once before the registry is read and video starts.
 *
 * FFXI_WII_WIDESCREEN=0 forces 4:3 (pillarboxed on a 16:9 TV), =1 forces
 * 16:9, and anything else follows Wii Settings (CONF_GetAspectRatio). Off the
 * console (be-host, host tests), WL_XB_WIDE stands in for that setting. The
 * launcher's settings.ini "widescreen" row is meant to set this variable.
 *
 * At 16:9 the game is told its window is XI_WIDE_W x 480 (host64.c), so it
 * projects and lays out its interface for the wider shape (hor+). The D3D8
 * device on GX squeezes that picture into the EFB's 640 columns (gfx_gx.c),
 * and the video interface stretches it back across the 16:9 screen (xiwl's
 * WL_WIDESCREEN_STRETCH).
 */
#pragma once

#include <stdlib.h>

#if defined(__wii__)
#include <ogc/conf.h>
#endif

/*
 * 850, not 853.3, so the 680 x 384 menus are exactly the window's shape at
 * wii.reg's 1.25 scale. Only then can FFXI_UI_DIRECT draw the menus straight
 * into the back buffer (d3d8.c's native_size). Otherwise they need their own
 * 1.2 MB target.
 */
#define XI_WIDE_W 850
#define XI_WIDE_H 480
#define XI_WIDE_MENU_W 680
#define XI_WIDE_MENU_H 384

/* 1: the console is set to 16:9 (off the console: WL_XB_WIDE is set). */
static inline int xi_wii_console_wide(void)
{
#if defined(__wii__)
	/* Safe to repeat. plat_window asks before xiwl's video inits it. */
	CONF_Init();
	return CONF_GetAspectRatio() == CONF_ASPECT_16_9;
#else
	return getenv("WL_XB_WIDE") != NULL;
#endif
}

/* 1: the game draws for 16:9. */
static inline int xi_wii_wide(void)
{
	static int wide = -1;

	if (wide < 0) {
		const char *e = getenv("FFXI_WII_WIDESCREEN");

		if (e && e[0] == '0' && !e[1])
			wide = 0;
		else if (e && e[0] == '1' && !e[1])
			wide = 1;
		else
			wide = xi_wii_console_wide();
	}
	return wide;
}

/* 1: the game draws 4:3 on a console set to 16:9, so it is pillarboxed. */
static inline int xi_wii_pillarbox(void)
{
	return !xi_wii_wide() && xi_wii_console_wide();
}

/* The game's window width. The height is 480 either way. */
static inline int xi_wii_view_w(void)
{
	return xi_wii_wide() ? XI_WIDE_W : 640;
}

/*
 * Extra MEM2 in KB the host keeps at 16:9, taken from the guest's frames
 * (plat_posix.c's plat_window); 0 at 4:3. Rounded down to the frames' 64 KB
 * steps. The wider view shows more of the zone, and its display lists grow
 * by about 450 KB in a crowd. FFXI_WII_WIDE_KEEP_KB overrides the default.
 */
#define XI_WIDE_KEEP_KB 448u
static inline unsigned int xi_wii_wide_keep_kb(void)
{
	if (!xi_wii_wide())
		return 0u;
	const char *e = getenv("FFXI_WII_WIDE_KEEP_KB");
	unsigned int kb = e && e[0] ? (unsigned int)strtoul(e, NULL, 10) :
				      XI_WIDE_KEEP_KB;
	return kb > 8192u ? 8192u : kb & ~63u;
}
