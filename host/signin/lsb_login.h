/* Signing in to a LandSandBoat server (lsb_login.c). */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct LsbLogin {
	uint32_t server; /* IPv4, host byte order */
	uint16_t auth_port, data_port, view_port; /* 54231, 54230, 54001 */
	const char *user;
	const char *password;
	const char *otp; /* "" when the account has none */
	/*
	 * A single-use launch token from a server's own launcher (for
	 * example, minted after a Discord login). Sent instead of the
	 * password and OTP. NULL for none.
	 */
	const char *login_token;
	/*
	 * Loader version sent at sign-in, "major.minor.patch". NULL or "" for
	 * LSB_LOADER_VERSION. xi_connect refuses versions it does not expect,
	 * and servers pin their own.
	 */
	const char *version;
	/*
	 * If not NULL (24 bytes): the version that worked after the server
	 * refused the one sent and named another, else "". Send it from the
	 * start next time.
	 */
	char *version_used;
	/*
	 * xiloader's "trust this computer". With an OTP on the account, a
	 * server token stands in for the code for 30 days. trust_name (the
	 * server as the player named it) keys the token saved for this user
	 * in the credential store (keychain.h), which is sent at every
	 * sign-in. NULL keeps none. trust asks the server for a token when
	 * the OTP is typed.
	 */
	const char *trust_name;
	int trust;
} LsbLogin;

/*
 * Loader version sent when none is given (LandSandBoat
 * src/login/auth_session.h SupportedXiloaderVersion; only major.minor is
 * checked). A server that wants another names it in its refusal, and
 * lsb_login signs in again with that. Current LandSandBoat wants 3.0.x.
 * 2.2 stays the default because tools/replay/staticserver.py speaks it.
 */
#define LSB_LOADER_VERSION "2.2.0"

/* Parses a loader version as major.minor.patch (each 0..65535), else 0. */
int lsb_parse_version(const char *s, int out[3]);

/*
 * Signs in on the auth port (TLS, xi_connect's JSON), opens the login
 * data connection and answers it for the rest of the run. Sets up what
 * FFXI's lobby traffic needs: the session hash in every lobby command
 * (ws2), the gamecore session, and from loader 3 on, the TLS relay for
 * the view connection. Returns 1, or 0 with a message.
 */
int lsb_login(const LsbLogin *l, char *err, size_t errn);

/* A server name or dotted quad as IPv4 (host order); 0 if unresolved. */
int net_resolve_ipv4(const char *name, uint32_t *out);
/*
 * Reads a line from the terminal without echo (the password prompt). 0
 * when there is no terminal.
 */
int read_secret(const char *prompt, char *out, size_t n);
