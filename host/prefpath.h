/*
 * The host's own data folder: SDL_GetPrefPath(XI_PREF_ORG, XI_PREF_APP).
 * That is ~/Library/Application Support/xi-on-anything/FFXI on macOS,
 * %APPDATA%\xi-on-anything\FFXI on Windows and
 * ~/.local/share/xi-on-anything/FFXI on Linux. The launcher and
 * tools/paths.py use the same root.
 *
 * XI_PREF_OLD_ORG is the root's old name. host64 renames it once at start
 * (pref_migrate in host64.c) so players keep their saves.
 */
#ifndef XI_PREFPATH_H
#define XI_PREFPATH_H

#define XI_PREF_ORG "xi-on-anything"
#define XI_PREF_APP "FFXI"
#define XI_PREF_OLD_ORG "FFXIRecompile"

#endif
