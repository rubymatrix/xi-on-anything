/*
 * Saves sign-in passwords in the OS credential store:
 *   - macOS: the keychain (generic passwords under one service).
 *   - Windows: Credential Manager (generic credentials).
 *   - Linux: the freedesktop Secret Service (GNOME Keyring, KWallet,
 *     KeePassXC) through libsecret. It is loaded on first use, so it is
 *     not a build dependency.
 *   - Android: the Keystore. Passwords are stored only encrypted with a
 *     key it holds (GameActivity.java).
 *   - UWP: the credential locker (platforms/xbox/app/Keychain.cpp).
 *   - Switch: encrypted files (see keychain.c).
 * Without a store (no libsecret, no Secret Service running) every call
 * fails and the player types the password each time.
 */
#pragma once

#include <stddef.h>

/* Copies key's saved password into out. 0 if there is none or no store. */
int keychain_get(const char *key, char *out, size_t n);
/* Saves (or replaces) key's password. 0 on failure. */
int keychain_set(const char *key, const char *password);
void keychain_delete(const char *key);
/*
 * 1 if there may be a store to save into. On Linux this means libsecret
 * loads. Whether a Secret Service answers is known only on use.
 */
int keychain_available(void);
