/* The game's packet decryption, wrapped on the Wii by addons_none.c. */
#pragma once
#include "guest.h"

extern GuestFn rt_wrap_packet_decrypt;
extern const GuestFn rt_orig_packet_decrypt;
