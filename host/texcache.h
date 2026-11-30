/*
 * D3DX's surface loads (a zone's mip chains) kept on disk, in
 * <data dir>/texcache.pack (texcache.c).
 */
#pragma once

/*
 * Opens the pack in data_dir (the cache folder if NULL) and installs the
 * wrap on a build that has it. FFXI_TEXCACHE=0 keeps D3DX alone.
 * FFXI_TEXCACHE=check runs D3DX on every hit and logs each difference.
 * FFXI_TEXCACHE_MB caps the pack (1024).
 */
void texcache_setup(const char *data_dir);

#include <stdint.h>

/*
 * The pack's identity (its header's second 8 bytes) for this FFXiMain build
 * and texload's encoder version (texload.h TEXLOAD_VERSION), since the pack
 * holds bytes that encoder wrote. Only on a build with the wrap.
 */
uint64_t texcache_id(int version);
