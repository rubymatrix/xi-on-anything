/* SPDX-License-Identifier: MIT */
#pragma once

#define XI_CARD_LOG_KEY_LEN 32u
#define XI_CARD_LOG_BEGIN "[card log] start "
#define XI_CARD_LOG_LIMIT (16u * 1024u * 1024u)

static inline int xi_card_log_key(const char *key)
{
	if (!key)
		return 0;
	for (unsigned int i = 0; i < XI_CARD_LOG_KEY_LEN; ++i)
		if (!((key[i] >= '0' && key[i] <= '9') ||
		      (key[i] >= 'a' && key[i] <= 'f')))
			return 0;
	return !key[XI_CARD_LOG_KEY_LEN];
}
