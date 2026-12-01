/*
 * Guest paths (R3). The guest always sees Windows paths:
 * "C:\Program Files (x86)\<vendor>\...", relative paths,
 * "FINAL FANTASY XI//FTABLE.DAT" with a doubled separator, "/" or "\".
 * vfs keeps the guest's current directory itself and never consults the
 * host's. It normalises every path to an absolute Windows form and maps it to
 * a host path through a mount table:
 *   Windows x64: no mounts needed; the normalised path is the host path.
 *   macOS: the player's copied install mounted where the retail installer
 *          put it, e.g. "C:\Program Files (x86)\<vendor>" ->
 *          "/Users/x/Library/Application Support/FFXI/<vendor>".
 * Guest strings are code page 1252 (k32.c); host paths are UTF-8.
 */
#pragma once

#include <stddef.h>

void vfs_init(const char *guest_cwd);
/* Adds a mapping: guest paths under guest_prefix live under host_prefix. host_prefix is a UTF-8
 * host path and is used as it is. Only the rest of a guest path is converted from the game's code
 * page. Longest prefix wins. A Windows path shorter than MAX_PATH (260 UTF-16 units) is at most
 * 778 bytes in UTF-8, so VFS_MOUNT_HOST holds it. Returns 0, and maps nothing, when there are too
 * many mounts or a prefix does not fit. */
#define VFS_MOUNT_HOST 1024
int vfs_mount(const char *guest_prefix, const char *host_prefix);

/* The absolute, normalised guest form of a guest path (GetFullPathNameA). 0 if it does not fit. */
int vfs_full_path(const char *guest, char *out, size_t n);
/* The host path for a guest path. 0 if it maps nowhere. */
int vfs_host_path(const char *guest, char *host, size_t n);
/* A host path as Windows would find it: on a case-sensitive host, each component that is not there
 * becomes its folder's entry under another case (installs ship "ROM/119/50.dat" for the game's
 * "50.DAT"), in place. For host code that opens the install's files itself (the addon host's
 * resources). */
void vfs_match_case(char *host_path);

/* DAT overlays, as XIPivot does them: a host folder laid out like the install's ROM*\ and sound*\
 * folders. A guest path through "ROM<n>\" or "sound<n>\" whose rest is in an overlay opens the
 * overlay's file instead (the first overlay added wins); everything else is the install's.
 * Adds every file under the folder's rom* and sound* children, or, when it has none, under each
 * child folder's, in name order. Returns the number of files it adds (0 if none or no folder);
 * each child folder taken is reported through report(name, files), when given. */
unsigned vfs_add_overlay(const char *host_dir,
			 void (*report)(const char *name, unsigned files));
/* The overlay's host file for a guest path, or 0 if no overlay has it. */
int vfs_overlay_path(const char *guest, char *host, size_t n);

const char *vfs_cwd(void);
/* Changes the guest's current directory (it must exist). */
int vfs_set_cwd(const char *guest);
