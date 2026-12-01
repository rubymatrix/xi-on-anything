/*
 * The zone load's texture work in native code (texload.c): D3DX's DXT block
 * encoder and the game's normal maps.
 */
#pragma once

/*
 * The encoder's output version, as texcache's pack keeps it. Bump it with
 * each change to the bytes texload writes, so a pack of old bytes starts
 * over (texcache.c build_id).
 */
#define TEXLOAD_VERSION 1

/*
 * Installs the wraps on a build that has them. FFXI_TEXLOAD=0 keeps the
 * translation. FFXI_TEXLOAD=check runs both and logs every difference.
 */
void texload_setup(void);
