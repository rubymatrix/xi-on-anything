/* The zone load's texture work in native code (host/texload.c): D3DX's DXT block encoder and the game's normal maps. */
#pragma once

/* Installs the wraps on a build that has them; FFXI_TEXLOAD=0 keeps the translation, FFXI_TEXLOAD=check runs both and logs
 * every difference. */
void texload_setup(void);
