/* Signing in to a LandSandBoat server.
 *
 * gamecore is our own and Winsock is our shim, so each piece of the sign-in has a direct home:
 *
 *   1. Auth (TLS 1.3 on current servers, port 54231, xi_connect): one JSON request - username,
 *      password, OTP, the loader version, command 0x10 (login), the saved trust token and whether
 *      to trust this computer - and one JSON reply: result 1 with account_id, the 16-byte
 *      session_hash and perhaps a new trust_token, another result, or error_message (xiloader
 *      src/login/auth_connection.cpp, LandSandBoat src/login/auth_session.cpp). A refusal names the
 *      version the server wants, and we sign in again with that. The hash is random now: it is also
 *      the account's credential on the server's profile service (src/profile), which xiloader
 *      connects the game's friend list, presence and messages to. We do not connect there; the game
 *      and the lobby do not need it.
 *      A launcher that has signed in already hands its account id and hash over in FFXI_LSB_SESSION
 *      instead, and this step is skipped: a second sign-in would replace the hash.
 *      The version signed in with picks the lobby's protocol: from loader 3 on (LandSandBoat's
 *      SupportedXiloaderVersion 3.0, 2026-11), the data and view ports speak TLS as well; before,
 *      plain TCP.
 *   2. The login data connection (54230, TLS from loader 3): we send 0xFE + the hash, then answer
 *      the server for the rest of the run - 0x01 with 0xA1 (account id, server address, hash),
 *      0x02 / 0x15 with 0xA2 and the server's fixed key, 0x03 (the character list) with nothing:
 *      our gamecore builds its character records from FFXiMain's own table. The requests carry no
 *      length and are framed by their fixed sizes (xiloader src/lobby/data_connection.cpp).
 *   3. The lobby (54001, the view port): every lobby command FFXiMain sends carries the session
 *      hash at +12, where the server looks for it (ws2_set_lobby_session). From loader 3 on, ws2
 *      sends FFXiMain's connect to a relay on 127.0.0.1 that carries it to the server over TLS
 *      (ws2_set_lobby_relay; xiloader src/client/polrelay.cpp).
 *   4. gamecore: the session value is what the profile service would have answered the game's
 *      status change with, md5(session hash); the game starts its zone key with it, and since LSB
 *      #11736 (2026-10-10) the map server does too. Servers before that key the zone with the
 *      loader's 0xA2 key, so that sends the same 16 bytes. Its command line carries the view port.
 *   5. The game's lobby host name resolves to the server (host64's --server). */
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#if !defined(FFXI_UWP) /* UWP apps have no SChannel and no console: uwp_bridge.h */
#include <security.h>
/* SCH_CREDENTIALS (TLS 1.3) is declared only with this, and it needs UNICODE_STRING */
#define SCHANNEL_USE_BLACKLISTS
#include <subauth.h>
#include <schannel.h>
#include <conio.h>
#include <io.h>
#endif
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <errno.h>
#include <fcntl.h>
#if !defined(__SWITCH__) /* the Switch: no terminal (read_secret) */
#include <termios.h>
#endif
#include <unistd.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#if defined(__EMSCRIPTEN__) /* the browser: sockets over the local server's WebSocket */
#include "net_web.h"
#define sock_close wn_close
#else
#define sock_close close
#endif
#endif

#if !defined(_WIN32) /* Windows has its own TLS: SChannel */
#include <mbedtls/ssl.h>
#include <psa/crypto.h>
#include <pthread.h>
#if MBEDTLS_VERSION_MAJOR < 4
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif
#endif

#include "lsb_login.h"
#include "plat.h"
#if defined(FFXI_UWP)
#include "uwp_bridge.h"
#endif
#include "../../runtime/portable/gamecore/gamecore_config.h"
#include "keychain.h"
#include "../../runtime/portable/winapi/ws2.h"

/* The loader 3 lobby needs TLS streams and a listening socket on 127.0.0.1: not in the UWP app (its
 * TLS is the app's one-shot exchange) or in the browser (its sockets go over a WebSocket) */
#if !defined(FFXI_UWP) && !defined(__EMSCRIPTEN__)
#define LSB_LOBBY_TLS 1
#endif

int lsb_parse_version(const char* s, int out[3])
{
    if (!s)
        return 0;
    for (int i = 0; i < 3; ++i)
    {
        if (*s < '0' || *s > '9')
            return 0;
        char* end;
        long v = strtol(s, &end, 10);
        if (v > 65535 || *end != (i < 2 ? '.' : 0))
            return 0;
        out[i] = (int)v;
        s = end + (i < 2);
    }
    return 1;
}

#define TIMEOUT_MS 15000

static sock_t tcp_connect(uint32_t server, uint16_t port, int timeout_ms, char* err, size_t errn)
{
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_BAD)
    {
        snprintf(err, errn, "no socket");
        return SOCK_BAD;
    }
#if !defined(__SWITCH__) /* the Switch: bio_recv waits by itself (an emulator's, Ryubing's, cut the read at ~70 ms) */
    if (timeout_ms)
    {
#if defined(_WIN32)
        DWORD tv = (DWORD)timeout_ms;
#else
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
#endif
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof tv);
    }
#else
    (void)timeout_ms;
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(server);
    if (connect(s, (struct sockaddr*)&a, sizeof a) != 0)
    {
        snprintf(err, errn, "cannot reach %u.%u.%u.%u:%u", server >> 24, (server >> 16) & 255, (server >> 8) & 255, server & 255, port);
        sock_close(s);
        return SOCK_BAD;
    }
    return s;
}

/* --- TLS over our own socket -----------------------------------------------------------------------
 * A LandSandBoat server speaks TLS on its auth port, and since xiloader 3 on its data and view ports
 * too. One connection type serves all three: tls_open connects and shakes hands (blocking, within
 * TIMEOUT_MS), tls_write sends all it is given, and tls_read returns the bytes there are (> 0), 0
 * when there are none yet (a read timeout, or a non-blocking socket with nothing to read), or -1
 * once the link is closed or broken. The certificate is not checked: private servers present
 * self-signed ones. */
#if defined(FFXI_UWP)
/* the app's (Windows.Networking.Sockets): the auth exchange only */
static int tls_exchange(uint32_t server, uint16_t port, const char* request, char* reply, size_t replyn, char* err, size_t errn)
{
    return uwp_tls_exchange(server, port, request, reply, replyn, err, errn);
}
#else
static int would_block(void)
{
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAETIMEDOUT;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

#if defined(MSG_NOSIGNAL)
#define SEND_FLAGS MSG_NOSIGNAL /* a closed peer is an error, not a signal */
#else
#define SEND_FLAGS 0
#endif

/* all of it, waiting out a full non-blocking socket for up to TIMEOUT_MS */
static int send_all(sock_t s, const void* p, size_t n)
{
    int waited = 0;
    for (size_t done = 0; done < n;)
    {
        long k = (long)send(s, (const char*)p + done, (int)(n - done), SEND_FLAGS);
        if (k > 0)
            done += (size_t)k, waited = 0;
        else if (k < 0 && would_block() && waited++ < TIMEOUT_MS)
            plat_sleep_ms(1);
        else
            return 0;
    }
    return 1;
}

/* > 0 bytes, 0 none yet, -1 closed or broken */
static long recv_some(sock_t s, void* p, size_t n)
{
    long k = (long)recv(s, (char*)p, (int)n, 0);
    return k > 0 ? k : k < 0 && would_block() ? 0 : -1;
}

typedef struct TlsConn
{
    sock_t s;
    int nonblocking; /* the caller made s non-blocking after the handshake */
#if defined(_WIN32)
    /* SChannel: the handshake by hand over the socket, records encrypted and decrypted in place */
    CredHandle cred;
    CtxtHandle ctx;
    int have_cred, have_ctx;
    SecPkgContext_StreamSizes sizes;
    size_t got;                 /* in: received, not decrypted yet */
    size_t plain_at, plain_len; /* plain: one record decrypted, not read yet */
    char in[32768];
    char plain[32768];
#else
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
#endif
    int inited, ready; /* the contexts are set up; the handshake is done */
#endif
} TlsConn;

#if defined(_WIN32)
/* Drives InitializeSecurityContext until it is done: the handshake (no context yet), or, on a
 * context, a TLS 1.3 post-handshake message DecryptMessage hands back with SEC_I_RENEGOTIATE: the
 * two session tickets a LandSandBoat server's OpenSSL sends right after the handshake each come
 * back that way. in[0..got] is what was received and not yet used; what is left over stays there. */
static int tls_drive(TlsConn* t, char* err, size_t errn)
{
    uint64_t until = plat_wall_ms() + TIMEOUT_MS;
    for (;;)
    {
        SecBuffer ib[2] = { { (unsigned long)t->got, SECBUFFER_TOKEN, t->in }, { 0, SECBUFFER_EMPTY, NULL } };
        SecBuffer ob[1] = { { 0, SECBUFFER_TOKEN, NULL } };
        SecBufferDesc id = { SECBUFFER_VERSION, 2, ib }, od = { SECBUFFER_VERSION, 1, ob };
        unsigned long flags = ISC_REQ_USE_SUPPLIED_CREDS | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_CONFIDENTIALITY |
            ISC_REQ_REPLAY_DETECT | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_STREAM;
        SECURITY_STATUS st = InitializeSecurityContextA(&t->cred, t->have_ctx ? &t->ctx : NULL, t->have_ctx ? NULL : (SEC_CHAR*)"ffxi",
            flags, 0, 0, t->have_ctx ? &id : NULL, 0, t->have_ctx ? NULL : &t->ctx, &od, &flags, NULL);
        t->have_ctx = 1;
        if (ib[1].BufferType == SECBUFFER_EXTRA)
        {
            memmove(t->in, t->in + (t->got - ib[1].cbBuffer), ib[1].cbBuffer);
            t->got = ib[1].cbBuffer;
        }
        else if (st != SEC_E_INCOMPLETE_MESSAGE)
            t->got = 0;
        if (ob[0].pvBuffer)
        {
            int sent = !ob[0].cbBuffer || send_all(t->s, ob[0].pvBuffer, ob[0].cbBuffer);
            FreeContextBuffer(ob[0].pvBuffer);
            if (!sent)
                st = SEC_E_INTERNAL_ERROR;
        }
        if (st == SEC_E_OK)
            return 1;
        if (st != SEC_I_CONTINUE_NEEDED && st != SEC_E_INCOMPLETE_MESSAGE)
        {
            snprintf(err, errn, "TLS handshake with the login server failed (0x%08lx)", (unsigned long)st);
            return 0;
        }
        long n;
        while ((n = t->got < sizeof t->in ? recv_some(t->s, t->in + t->got, sizeof t->in - t->got) : -1) == 0 && plat_wall_ms() < until)
            if (t->nonblocking)
                plat_sleep_ms(1);
        if (n <= 0)
        {
            snprintf(err, errn, "TLS handshake with the login server failed (connection closed)");
            return 0;
        }
        t->got += (size_t)n;
    }
}

/* The credentials for one try. Current LandSandBoat servers speak TLS 1.3 only (src/login/handler.h:
 * asio::ssl::context::tlsv13_server; xiloader src/network.cpp sets the same minimum), which
 * SChannel offers only through SCH_CREDENTIALS (SCHANNEL_CRED stops at TLS 1.2; TLS 1.3 itself
 * needs Windows 11 or Server 2022). Try 0 asks for TLS 1.2 or 1.3 that way; try 1 is the older
 * SCHANNEL_CRED with the system's protocols, for Windows without SCH_CREDENTIALS. */
static int tls_credentials(int attempt, CredHandle* cred)
{
    const DWORD flags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
#if defined(SCH_CREDENTIALS_VERSION)
    if (attempt == 0)
    {
        TLS_PARAMETERS tp;
        memset(&tp, 0, sizeof tp);
        tp.grbitDisabledProtocols = (DWORD) ~(SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT);
        SCH_CREDENTIALS sc;
        memset(&sc, 0, sizeof sc);
        sc.dwVersion = SCH_CREDENTIALS_VERSION;
        sc.dwFlags = flags;
        sc.cTlsParameters = 1;
        sc.pTlsParameters = &tp;
        return AcquireCredentialsHandleA(NULL, (SEC_CHAR*)UNISP_NAME_A, SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, cred, NULL) == SEC_E_OK;
    }
#else
    if (attempt == 0)
        return 0;
#endif
    SCHANNEL_CRED sc;
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.dwFlags = flags;
    return AcquireCredentialsHandleA(NULL, (SEC_CHAR*)UNISP_NAME_A, SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, cred, NULL) == SEC_E_OK;
}

static void tls_close(TlsConn* t)
{
    if (t->have_ctx)
        DeleteSecurityContext(&t->ctx), t->have_ctx = 0;
    if (t->have_cred)
        FreeCredentialsHandle(&t->cred), t->have_cred = 0;
    if (t->s != SOCK_BAD)
        sock_close(t->s), t->s = SOCK_BAD;
    SecureZeroMemory(t->in, sizeof t->in);
    SecureZeroMemory(t->plain, sizeof t->plain);
    t->got = t->plain_at = t->plain_len = 0;
}

static int tls_open(TlsConn* t, uint32_t server, uint16_t port, char* err, size_t errn)
{
    memset(t, 0, sizeof *t);
    t->s = SOCK_BAD;
    /* a handshake that fails is tried again, on a new connection, with the next credentials;
     * nothing has been sent yet */
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        tls_close(t);
        if (!tls_credentials(attempt, &t->cred))
        {
            snprintf(err, errn, "TLS setup failed");
            continue;
        }
        t->have_cred = 1;
        t->s = tcp_connect(server, port, TIMEOUT_MS, err, errn);
        if (t->s == SOCK_BAD)
            break;
        if (tls_drive(t, err, errn))
        {
            if (QueryContextAttributesA(&t->ctx, SECPKG_ATTR_STREAM_SIZES, &t->sizes) == SEC_E_OK)
                return 1;
            snprintf(err, errn, "TLS setup failed");
            break;
        }
    }
    tls_close(t);
    return 0;
}

/* record by record */
static int tls_write(TlsConn* t, const void* p, size_t n)
{
    const SecPkgContext_StreamSizes* sz = &t->sizes;
    size_t cap = sz->cbHeader + sz->cbMaximumMessage + sz->cbTrailer;
    char* rec = (char*)malloc(cap);
    int ok = rec != NULL;
    for (size_t done = 0; ok && done < n;)
    {
        size_t part = n - done < sz->cbMaximumMessage ? n - done : sz->cbMaximumMessage;
        memcpy(rec + sz->cbHeader, (const char*)p + done, part);
        SecBuffer b[4] = { { sz->cbHeader, SECBUFFER_STREAM_HEADER, rec }, { (unsigned long)part, SECBUFFER_DATA, rec + sz->cbHeader },
            { sz->cbTrailer, SECBUFFER_STREAM_TRAILER, rec + sz->cbHeader + part }, { 0, SECBUFFER_EMPTY, NULL } };
        SecBufferDesc d = { SECBUFFER_VERSION, 4, b };
        ok = EncryptMessage(&t->ctx, 0, &d, 0) == SEC_E_OK && send_all(t->s, rec, b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer);
        done += part;
    }
    if (rec)
    {
        SecureZeroMemory(rec, cap);
        free(rec);
    }
    return ok;
}

static long tls_read(TlsConn* t, void* p, size_t n)
{
    for (;;)
    {
        if (t->plain_len)
        {
            size_t k = n < t->plain_len ? n : t->plain_len;
            memcpy(p, t->plain + t->plain_at, k);
            t->plain_at += k, t->plain_len -= k;
            return (long)k;
        }
        if (t->got)
        {
            SecBuffer b[4] = { { (unsigned long)t->got, SECBUFFER_DATA, t->in }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL },
                { 0, SECBUFFER_EMPTY, NULL } };
            SecBufferDesc d = { SECBUFFER_VERSION, 4, b };
            SECURITY_STATUS st = DecryptMessage(&t->ctx, &d, 0, NULL);
            if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE)
            {
                SecBuffer *data = NULL, *extra = NULL;
                for (int i = 1; i < 4; ++i)
                    if (b[i].BufferType == SECBUFFER_DATA)
                        data = &b[i];
                    else if (b[i].BufferType == SECBUFFER_EXTRA)
                        extra = &b[i];
                if (data && data->cbBuffer)
                {
                    size_t k = data->cbBuffer < sizeof t->plain ? data->cbBuffer : sizeof t->plain;
                    memcpy(t->plain, data->pvBuffer, k);
                    t->plain_at = 0, t->plain_len = k;
                }
                if (extra)
                    memmove(t->in, t->in + (t->got - extra->cbBuffer), extra->cbBuffer), t->got = extra->cbBuffer;
                else
                    t->got = 0;
                /* a TLS 1.3 post-handshake message (a session ticket), which SChannel wants
                 * InitializeSecurityContext to take: what follows it is in the extra buffer */
                char e[96];
                if (st == SEC_I_RENEGOTIATE && !tls_drive(t, e, sizeof e))
                    return -1;
                continue;
            }
            if (st != SEC_E_INCOMPLETE_MESSAGE)
                return -1; /* the server's close_notify (SEC_I_CONTEXT_EXPIRED), or a broken record */
        }
        if (t->got == sizeof t->in)
            return -1;
        long k = recv_some(t->s, t->in + t->got, sizeof t->in - t->got);
        if (k <= 0)
            return k;
        t->got += (size_t)k;
    }
}
#else
static int bio_send(void* ctx, const unsigned char* buf, size_t len)
{
    TlsConn* t = (TlsConn*)ctx;
    long n = (long)send(t->s, (const char*)buf, (int)len, SEND_FLAGS);
    if (n >= 0)
        return (int)n;
    return t->nonblocking && would_block() ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int bio_recv(void* ctx, unsigned char* buf, size_t len)
{
    TlsConn* t = (TlsConn*)ctx;
#if defined(__SWITCH__)
    /* TIMEOUT_MS by looking without taking, slept between: an emulator's sockets (Ryubing's) end a
     * read under SO_RCVTIMEO after ~70 ms with ETIMEDOUT, too soon for a server across the internet,
     * and a blocking recv parked in its one-thread service holds up every other socket call */
    for (int waited = 0; !t->nonblocking; waited += 20)
    {
        char peek;
        long k = (long)recv(t->s, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
        if (k >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            break;
        if (waited >= TIMEOUT_MS)
            return MBEDTLS_ERR_SSL_TIMEOUT;
        usleep(20000);
    }
#endif
    long n = (long)recv(t->s, (char*)buf, (int)len, 0);
    if (n > 0)
        return (int)n;
    if (n == 0)
        return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    if (!would_block()) /* broken: the data thread stops instead of reading it again */
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return t->nonblocking ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_TIMEOUT;
}

#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
#define TLS_TICKET MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
#else
#define TLS_TICKET MBEDTLS_ERR_SSL_WANT_READ
#endif

/* mbedtls is built without MBEDTLS_THREADING_C, and its PSA key store and random generator serve every
 * connection (the lobby's data and relay threads each have one): one thread at a time is inside it. Only
 * a handshake, and the sign-in's exchange, wait on the network in there; the lobby's connections are
 * non-blocking after their handshake, and their threads sleep outside it. */
static pthread_mutex_t g_tls_lock = PTHREAD_MUTEX_INITIALIZER;

static void tls_close(TlsConn* t)
{
    if (t->inited)
    {
        pthread_mutex_lock(&g_tls_lock);
        if (t->ready)
            mbedtls_ssl_close_notify(&t->ssl);
        mbedtls_ssl_free(&t->ssl);
        mbedtls_ssl_config_free(&t->conf);
#if MBEDTLS_VERSION_MAJOR < 4
        mbedtls_ctr_drbg_free(&t->drbg);
        mbedtls_entropy_free(&t->entropy);
#endif
        pthread_mutex_unlock(&g_tls_lock);
        t->inited = t->ready = 0;
    }
    if (t->s != SOCK_BAD)
        sock_close(t->s), t->s = SOCK_BAD;
}

static int tls_open(TlsConn* t, uint32_t server, uint16_t port, char* err, size_t errn)
{
    memset(t, 0, sizeof *t);
    t->s = tcp_connect(server, port, TIMEOUT_MS, err, errn);
    if (t->s == SOCK_BAD)
        return 0;
    pthread_mutex_lock(&g_tls_lock);
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->drbg);
    mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy, (const unsigned char*)"lsblogin", 8);
#endif
    t->inited = 1;
    int r;
    if (psa_crypto_init() != PSA_SUCCESS ||
        mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
    {
        snprintf(err, errn, "TLS setup failed");
        goto fail;
    }
    /* TLS 1.2 or 1.3: current servers speak only 1.3 (xiloader src/network.cpp asks for nothing
     * less), older ones 1.2 as well */
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
#if MBEDTLS_VERSION_MAJOR < 4
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
#endif
    if (mbedtls_ssl_setup(&t->ssl, &t->conf))
    {
        snprintf(err, errn, "TLS setup failed");
        goto fail;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    while ((r = mbedtls_ssl_handshake(&t->ssl)) != 0)
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
        {
            snprintf(err, errn, "TLS handshake with the login server failed (-0x%04x)", (unsigned)-r);
            goto fail;
        }
    pthread_mutex_unlock(&g_tls_lock);
    t->ready = 1;
    return 1;
fail:
    pthread_mutex_unlock(&g_tls_lock);
    tls_close(t);
    return 0;
}

static int tls_write(TlsConn* t, const void* p, size_t n)
{
    int waited = 0;
    for (size_t done = 0; done < n;)
    {
        pthread_mutex_lock(&g_tls_lock);
        int r = mbedtls_ssl_write(&t->ssl, (const unsigned char*)p + done, n - done);
        pthread_mutex_unlock(&g_tls_lock);
        if (r > 0)
            done += (size_t)r, waited = 0;
        else if ((r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == TLS_TICKET) && waited++ < TIMEOUT_MS)
        {
            if (t->nonblocking)
                plat_sleep_ms(1);
        }
        else
            return 0;
    }
    return 1;
}

static long tls_read(TlsConn* t, void* p, size_t n)
{
    pthread_mutex_lock(&g_tls_lock);
    int r = mbedtls_ssl_read(&t->ssl, (unsigned char*)p, n);
    pthread_mutex_unlock(&g_tls_lock);
    if (r > 0)
        return r;
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_TIMEOUT || r == TLS_TICKET)
        return 0;
    return -1;
}
#endif

/* one request, one reply (the first record with data in it, NUL-terminated); 0 with a message on failure */
static int tls_exchange(uint32_t server, uint16_t port, const char* request, char* reply, size_t replyn, char* err, size_t errn)
{
    TlsConn* t = (TlsConn*)malloc(sizeof *t);
    if (!t)
    {
        snprintf(err, errn, "out of memory");
        return 0;
    }
    int ok = 0;
    if (tls_open(t, server, port, err, errn))
    {
        if (!tls_write(t, request, strlen(request)))
            snprintf(err, errn, "could not send the login request");
        else
        {
            uint64_t until = plat_wall_ms() + TIMEOUT_MS;
            long k;
            while ((k = tls_read(t, reply, replyn - 1)) == 0 && plat_wall_ms() < until)
                ;
            if (k > 0)
                reply[k] = 0, ok = 1;
            else
                snprintf(err, errn, "the login server did not reply");
        }
    }
    tls_close(t);
    free(t);
    return ok;
}
#endif

/* --- the little JSON xi_connect speaks ------------------------------------------------------------- */
static void json_string(char* out, size_t n, const char* s)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *s && o + 7 < n; ++s)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            out[o++] = '\\', out[o++] = (char)c;
        else if (c < 0x20)
            o += (size_t)snprintf(out + o, n - o, "\\u%04x", c);
        else
            out[o++] = (char)c;
    }
    out[o++] = '"';
    out[o] = 0;
}

/* the value after "key": in a flat object, or NULL */
static const char* json_find(const char* j, const char* key)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char* p = strstr(j, pat);
    if (!p)
        return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':')
        p++;
    return p;
}

static int json_int(const char* j, const char* key, long long* out)
{
    const char* p = json_find(j, key);
    if (!p || !((*p >= '0' && *p <= '9') || *p == '-'))
        return 0;
    *out = strtoll(p, NULL, 10);
    return 1;
}

/* a JSON string's text, unescaped (\uXXXX beyond ASCII as '?') */
static int json_str(const char* j, const char* key, char* out, size_t n)
{
    const char* p = json_find(j, key);
    if (!p || *p != '"')
        return 0;
    size_t o = 0;
    for (++p; *p && *p != '"' && o + 1 < n; ++p)
    {
        if (*p == '\\' && p[1])
        {
            ++p;
            if (*p == 'u')
            {
                /* \uXXXX: ASCII as itself, anything else as '?' */
                char hex[5] = { 0 };
                int k = 0;
                for (; k < 4 && isxdigit((unsigned char)p[1]); ++k)
                    hex[k] = *++p;
                unsigned long c = strtoul(hex, NULL, 16);
                out[o++] = k == 4 && c < 0x80 ? (char)c : '?';
            }
            else
                out[o++] = *p == 'n' ? '\n' : *p == 'r' ? '\r' : *p == 't' ? '\t' : *p == 'b' ? '\b' : *p == 'f' ? '\f' : *p;
        }
        else
            out[o++] = *p;
    }
    out[o] = 0;
    return 1;
}

/* --- the session key value ------------------------------------------------------------------------ */
/* MD5 (RFC 1321), for the key value: LSB's profile service hands the game md5(session hash) as its
 * status answer's random value, and the zone key starts with those 16 bytes (src/profile/data/accounts.cpp
 * keyValue). Here, not mbedtls: the Windows build signs in over SChannel. */
static void md5(const uint8_t* msg, size_t len, uint8_t out[16])
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };
    static const uint8_t R[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
    uint32_t h[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    size_t total = (len + 8) / 64 * 64 + 64;
    for (size_t off = 0; off < total; off += 64)
    {
        uint8_t block[64];
        for (size_t i = 0; i < 64; ++i)
        {
            size_t at = off + i;
            block[i] = at < len ? msg[at] : at == len ? 0x80 : 0;
        }
        if (off + 64 == total)
            for (int i = 0; i < 8; ++i)
                block[56 + i] = (uint8_t)((uint64_t)len * 8 >> (8 * i));
        uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t)block[4 * i] | (uint32_t)block[4 * i + 1] << 8 | (uint32_t)block[4 * i + 2] << 16 | (uint32_t)block[4 * i + 3] << 24;
        for (int i = 0; i < 64; ++i)
        {
            uint32_t f;
            int g;
            if (i < 16)
                f = (b & c) | (~b & d), g = i;
            else if (i < 32)
                f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
            else if (i < 48)
                f = b ^ c ^ d, g = (3 * i + 5) & 15;
            else
                f = c ^ (b | ~d), g = (7 * i) & 15;
            uint32_t t = d, x = a + f + K[i] + w[g];
            int r = R[(i >> 4) * 4 + (i & 3)];
            d = c, c = b, b = b + (x << r | x >> (32 - r)), a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d;
    }
    for (int i = 0; i < 16; ++i)
        out[i] = (uint8_t)(h[i / 4] >> (8 * (i % 4)));
}

/* --- the login data connection ---------------------------------------------------------------------
 * The server's requests carry no length: 0x01, 0x02 and 0x15 are 5 bytes, the character list (0x03)
 * 0x148 (xiloader src/lobby/data_connection.cpp). A read can end inside one or hold several. */
typedef struct DataConn
{
    sock_t s; /* loader 2: plain TCP */
#if defined(LSB_LOBBY_TLS)
    TlsConn* tls; /* loader 3: TLS, in place of s */
#endif
    uint32_t account, server;
    uint8_t hash[16];
    uint8_t key_value[16]; /* md5(hash): gamecore's session value */
} DataConn;

static DataConn g_data;

static size_t data_request_size(uint8_t type)
{
    switch (type)
    {
    case 0x01: case 0x02: case 0x15: return 5;
    case 0x03: return 0x148;
    default: return 0;
    }
}

/* > 0 bytes, 0 none yet (TLS: nothing to read on the non-blocking socket), -1 closed */
static long data_recv(DataConn* d, uint8_t* p, size_t n)
{
#if defined(LSB_LOBBY_TLS)
    if (d->tls)
        return tls_read(d->tls, p, n);
#endif
#if defined(__SWITCH__)
    /* looks without taking or waiting, and sleeps between: an emulator's sockets service (Ryubing's)
     * answers one request at a time, a recv parked in it held up every other socket call (the lobby's,
     * with the guest lock held: the game froze), and its poll sleeps 50 ms in it when nothing is there */
    for (;;)
    {
        char peek;
        long k = (long)recv(d->s, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
        if (k >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            break;
        usleep(20000);
    }
#endif
    long k = (long)recv(d->s, (char*)p, (int)n, 0);
    return k > 0 ? k : -1;
}

static int data_send(DataConn* d, const uint8_t* p, size_t n)
{
#if defined(LSB_LOBBY_TLS)
    if (d->tls)
        return tls_write(d->tls, p, n);
#endif
    return send(d->s, (const char*)p, (int)n, 0) > 0;
}

static void data_thread(void* arg)
{
    DataConn* d = (DataConn*)arg;
    uint8_t in[4096], out[28];
    size_t have = 0;
    for (;;)
    {
        long n = data_recv(d, in + have, sizeof in - have);
        if (n == 0)
        {
            plat_sleep_ms(10);
            continue;
        }
        if (n < 0)
        {
            fprintf(stderr, "[lsb] login data connection closed\n");
            return;
        }
        have += (size_t)n;
        size_t at = 0;
        while (at < have)
        {
            size_t size = data_request_size(in[at]);
            if (!size) /* no telling where the next one starts */
            {
                at = have;
                break;
            }
            if (have - at < size)
                break;
            uint8_t type = in[at];
            at += size;
            memset(out, 0, sizeof out);
            switch (type)
            {
            case 0x01: /* who is this: the account, the server as the client sees it, the hash */
                out[0] = 0xA1;
                for (int i = 0; i < 4; ++i)
                    out[1 + i] = (uint8_t)(d->account >> (8 * i));
                for (int i = 0; i < 4; ++i) /* in_addr bytes: a.b.c.d */
                    out[5 + i] = (uint8_t)(d->server >> (24 - 8 * i));
                memcpy(out + 12, d->hash, 16);
                break;
            case 0x02:
            case 0x15: /* the key: the session value (servers before LSB #11736 key the zone with it), and the
                        * counter's constant; newer servers take both from the profile hash and the lobby */
                out[0] = 0xA2;
                memcpy(out + 1, d->key_value, 16);
                out[17] = 0x58, out[18] = 0xE0, out[19] = 0x5D, out[20] = 0xAD;
                break;
            default: /* 0x03 the character list: our gamecore builds its records from FFXiMain's table */
                continue;
            }
            if (!data_send(d, out, sizeof out))
            {
                fprintf(stderr, "[lsb] login data connection lost\n");
                return;
            }
            /* the server takes one reply per read: two that arrive together lose the second
             * (xiloader waits as long between them) */
            plat_sleep_ms(100);
        }
        memmove(in, in + at, have - at);
        have -= at;
    }
}

#if defined(LSB_LOBBY_TLS)
/* --- the lobby relay (loader 3) --------------------------------------------------------------------
 * Since xiloader 3 the view port speaks TLS too. FFXiMain dials it in the clear, so ws2 sends that
 * connect to a listener here on 127.0.0.1 (ws2_set_lobby_relay), and each connection it takes is
 * carried to the server over TLS, its bytes as they are, both ways (xiloader
 * src/client/polrelay.cpp, the view listener). ws2 has stamped the session hash into the game's
 * lobby commands before they get here. A thread per connection moves bytes whenever either side has
 * some and sleeps 2 ms when neither has: no select, which the Switch's sockets do not share with the
 * host's. */
typedef struct RelayConn
{
    sock_t local;
    TlsConn tls;
} RelayConn;

static sock_t g_relay = SOCK_BAD;
static uint16_t g_relay_local; /* the listener's port */
static uint32_t g_relay_server;
static uint16_t g_relay_port; /* the server's view port */

static int set_nonblocking(sock_t s)
{
#if defined(_WIN32)
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
#else
    int f = fcntl(s, F_GETFL, 0);
    return f != -1 && fcntl(s, F_SETFL, f | O_NONBLOCK) == 0;
#endif
}

static void relay_conn(void* arg)
{
    RelayConn* r = (RelayConn*)arg;
    char err[160], buf[16384];
    if (!tls_open(&r->tls, g_relay_server, g_relay_port, err, sizeof err))
        fprintf(stderr, "[lsb] lobby relay: %s\n", err);
    else if (!set_nonblocking(r->local) || !set_nonblocking(r->tls.s))
        fprintf(stderr, "[lsb] lobby relay: the sockets would not go non-blocking\n");
    else
    {
        r->tls.nonblocking = 1;
        for (;;)
        {
            int moved = 0;
            long k = recv_some(r->local, buf, sizeof buf);
            if (k < 0) /* the game closed it */
                break;
            if (k > 0)
            {
                if (!tls_write(&r->tls, buf, (size_t)k))
                    break;
                moved = 1;
            }
            while ((k = tls_read(&r->tls, buf, sizeof buf)) > 0)
            {
                if (!send_all(r->local, buf, (size_t)k))
                {
                    k = -1;
                    break;
                }
                moved = 1;
            }
            if (k < 0) /* the server closed it: what it sent is with the game now */
                break;
            if (!moved)
                plat_sleep_ms(2);
        }
    }
    tls_close(&r->tls);
    sock_close(r->local);
    free(r);
}

static void relay_accept(void* arg)
{
    (void)arg;
    for (;;)
    {
        sock_t c = accept(g_relay, NULL, NULL);
        if (c == SOCK_BAD) /* nothing yet, or a connection gone before it was taken: the listener stays */
        {
            plat_sleep_ms(20);
            continue;
        }
        RelayConn* r = (RelayConn*)malloc(sizeof *r);
        if (r)
            r->local = c;
        if (!r || !plat_thread_start(relay_conn, r))
        {
            sock_close(c);
            free(r);
        }
    }
}

/* The listener, made once (a later sign-in keeps it), carrying to this server's view port. It is
 * non-blocking, and relay_accept sleeps between tries: a blocking accept parked in the Switch's
 * sockets service (an emulator's, Ryubing's, serves one call at a time) holds up every other socket
 * call (docs/platforms/switch-dev.md). */
static int relay_start(uint32_t server, uint16_t view_port, char* err, size_t errn)
{
    g_relay_server = server, g_relay_port = view_port;
    if (g_relay == SOCK_BAD)
    {
        struct sockaddr_in a;
        socklen_t len = sizeof a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == SOCK_BAD || bind(s, (struct sockaddr*)&a, sizeof a) != 0 || getsockname(s, (struct sockaddr*)&a, &len) != 0 ||
            listen(s, 8) != 0 || !set_nonblocking(s))
        {
            snprintf(err, errn, "the lobby relay could not listen on 127.0.0.1");
            if (s != SOCK_BAD)
                sock_close(s);
            return 0;
        }
        g_relay = s;
        if (!plat_thread_start(relay_accept, NULL))
        {
            snprintf(err, errn, "the lobby relay could not start");
            sock_close(s);
            g_relay = SOCK_BAD;
            return 0;
        }
        g_relay_local = ntohs(a.sin_port);
    }
    fprintf(stderr, "[lsb] lobby relay: 127.0.0.1:%u carries the view port %u over TLS\n", g_relay_local, view_port);
    ws2_set_lobby_relay(g_relay_local);
    return 1;
}
#endif

int net_resolve_ipv4(const char* name, uint32_t* out)
{
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res)
        return 0;
    *out = ntohl(((struct sockaddr_in*)res->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(res);
    return 1;
}

int read_secret(const char* prompt, char* out, size_t n)
{
#if defined(FFXI_UWP) || defined(__SWITCH__)
    (void)prompt, (void)out, (void)n;
    return 0; /* no terminal: the app asks */
#elif defined(_WIN32)
    if (!_isatty(_fileno(stdin)))
        return 0;
    fputs(prompt, stderr);
    size_t o = 0;
    for (int c; (c = _getch()) != '\r' && c != '\n' && c != EOF;)
        if (c == 8 && o)
            o--;
        else if (c >= 32 && o + 1 < n)
            out[o++] = (char)c;
    out[o] = 0;
    fputs("\n", stderr);
    return 1;
#else
    if (!isatty(STDIN_FILENO))
        return 0;
    fputs(prompt, stderr);
    fflush(stderr);
    struct termios old, quiet;
    tcgetattr(STDIN_FILENO, &old);
    quiet = old;
    quiet.c_lflag &= ~(tcflag_t)ECHO;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    int ok = fgets(out, (int)n, stdin) != NULL;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    fputs("\n", stderr);
    if (!ok)
        return 0;
    out[strcspn(out, "\r\n")] = 0;
    return 1;
#endif
}

/* The version a refusal names, an x (or *, or a missing patch) as 0. Servers word it differently -
 * "Unsupported ... version 1.0.0.\nThis server requires version 2.2.x.", "Please update to version
 * '2.0.x'", "Needs 2.2.x" - so every major.minor[.patch] in the message is a candidate and
 * the last one other than the version we sent wins (the requirement follows the echo of ours). */
static int server_version(const char* message, const int sent[3], int out[3])
{
    int found = 0;
    for (const char* p = message; *p; ++p)
    {
        if (*p < '0' || *p > '9' || (p > message && (p[-1] == '.' || (p[-1] >= '0' && p[-1] <= '9'))))
            continue;
        int v[3] = { 0, 0, 0 }, parts = 0;
        const char* q = p;
        while (parts < 3)
        {
            if (*q >= '0' && *q <= '9')
            {
                char* end;
                long n = strtol(q, &end, 10);
                if (n > 65535)
                    break;
                v[parts++] = (int)n;
                q = end;
            }
            else if (parts == 2 && (*q == 'x' || *q == 'X' || *q == '*'))
                v[parts++] = 0, ++q;
            else
                break;
            if (parts == 3 || *q != '.' || !q[1] || !(q[1] == 'x' || q[1] == 'X' || q[1] == '*' || (q[1] >= '0' && q[1] <= '9')))
                break;
            ++q;
        }
        if (parts < 2)
            continue;
        if (memcmp(v, sent, sizeof v) || !found)
        {
            memcpy(out, v, sizeof v);
            found = memcmp(v, sent, sizeof v) ? 2 : 1;
        }
        p = q - 1;
    }
    return found == 2;
}

/* --- trust tokens ----------------------------------------------------------------------------------
 * xiloader keeps them per server and user with their expiry, in a DPAPI-sealed file
 * (src/trust_token.cpp); ours go in the credential store as "<expires> <token>" under
 * "lsbtrust:<server>:<user>". Where there is no store (keychain.h) none is kept, and an account
 * with an OTP asks for the code every time, as before. */
static void trust_key(const LsbLogin* l, char* out, size_t n)
{
    snprintf(out, n, "lsbtrust:%s:%s", l->trust_name, l->user);
}

/* the saved token, "" for none; an expired one is forgotten (xiloader loadTrustToken) */
static void trust_load(const LsbLogin* l, char* out, size_t n)
{
    out[0] = 0;
    if (!l->trust_name)
        return;
    char key[400], v[256];
    trust_key(l, key, sizeof key);
    if (!keychain_get(key, v, sizeof v))
        return;
    char* sp;
    long long expires = strtoll(v, &sp, 10);
    if (*sp == ' ' && expires > (long long)time(NULL))
        snprintf(out, n, "%s", sp + 1);
    else
        keychain_delete(key);
    memset(v, 0, sizeof v);
}

static void trust_forget(const LsbLogin* l)
{
    if (!l->trust_name)
        return;
    char key[400];
    trust_key(l, key, sizeof key);
    keychain_delete(key);
}

/* the token a sign-in handed out: trust_expires (seconds since 1970) when the server says, else
 * 30 days, LandSandBoat's lifetime (src/login/otp_helpers.h saveTrustToken; xiloader
 * src/command_handler.h does the same) */
static void trust_save(const LsbLogin* l, const char* reply)
{
    char token[200], key[400], v[256];
    if (!json_str(reply, "trust_token", token, sizeof token) || !token[0])
        return;
    long long now = (long long)time(NULL), expires;
    if (!json_int(reply, "trust_expires", &expires))
        expires = now + 30 * 24 * 60 * 60;
    if (!l->trust_name)
        return;
    trust_key(l, key, sizeof key);
    snprintf(v, sizeof v, "%lld %s", expires, token);
    if (keychain_set(key, v))
        fprintf(stderr, "[lsb] this computer is trusted for %lld days\n", (expires - now) / (24 * 60 * 60));
    else
        fprintf(stderr, "[lsb] the server trusts this computer, but there is nowhere to keep its token\n");
    memset(token, 0, sizeof token), memset(v, 0, sizeof v);
}

/* FFXI_LSB_SESSION, "<account id>:<the session hash in 32 hex digits>": a sign-in the launcher has
 * made already. Signing in again would replace the hash, which is also the account's credential on
 * the server's profile server, where the launcher keeps its friends session with it. */
static int session_from_env(long long* account, uint8_t hash[16])
{
    const char* v = getenv("FFXI_LSB_SESSION");
    if (!v || !*v)
        return 0;
    char* end;
    unsigned long long id = strtoull(v, &end, 10);
    if (end == v || *end != ':' || id == 0 || id > 0xFFFFFFFFull || strlen(end + 1) != 32)
        return 0;
    for (int i = 0; i < 16; ++i)
    {
        char byte[3] = { end[1 + 2 * i], end[2 + 2 * i], 0 };
        if (!isxdigit((unsigned char)byte[0]) || !isxdigit((unsigned char)byte[1]))
            return 0;
        hash[i] = (uint8_t)strtoul(byte, NULL, 16);
    }
    *account = (long long)id;
    return 1;
}

/* The auth exchange: the account id and its new session hash. version is the loader version sent;
 * when the server names another one, it is the one signed in with afterwards. */
static int lsb_auth(const LsbLogin* l, int version[3], long long* account_out, uint8_t hash_out[16], char* err, size_t errn)
{
    char user[160], pass[160], otp[64], token[600], trust[200], req[1600];
    json_string(user, sizeof user, l->user);
    json_string(pass, sizeof pass, l->password ? l->password : "");
    json_string(otp, sizeof otp, l->otp ? l->otp : "");
    /* the trust token saved for this server and user, sent with every login (xiloader
     * src/network.cpp: trust_token and trust_this_computer go with command 0x10 only) */
    {
        char t[160];
        trust_load(l, t, sizeof t);
        json_string(trust, sizeof trust, t);
        memset(t, 0, sizeof t);
    }
    /* login_token, which some servers add: their launcher's single-use token
     * stands in for the password and the OTP */
    token[0] = 0;
    if (l->login_token && *l->login_token)
    {
        char t[560];
        json_string(t, sizeof t, l->login_token);
        snprintf(token, sizeof token, "\"login_token\":%s,", t);
    }
    char reply[8192], message[512];
    int adopted = 0;
    for (int attempt = 0;; ++attempt)
    {
        snprintf(req, sizeof req,
            "{\"command\":16,%s\"new_password\":\"\",\"otp\":%s,\"password\":%s,\"trust_this_computer\":%s,"
            "\"trust_token\":%s,\"username\":%s,\"version\":[%d,%d,%d]}",
            token, otp, pass, l->trust ? "true" : "false", trust, user, version[0], version[1], version[2]);
        int ok = tls_exchange(l->server, l->auth_port, req, reply, sizeof reply, err, errn);
        memset(req, 0, sizeof req);
        if (!ok)
        {
            memset(pass, 0, sizeof pass), memset(trust, 0, sizeof trust);
            return 0;
        }
        /* A version the server refuses names the one it wants ("This server requires version
         * 2.2.x."). Sign in again with that (x as 0) and report it for next time; a second refusal
         * naming yet another version is followed too, up to a few tries. */
        int want[3];
        if (attempt < 3 && json_str(reply, "error_message", message, sizeof message)
            && server_version(message, version, want))
        {
            fprintf(stderr, "[lsb] the server wants loader version %d.%d.%d, not %d.%d.%d: signing in with that\n",
                want[0], want[1], want[2], version[0], version[1], version[2]);
            memcpy(version, want, sizeof want);
            adopted = 1;
            continue;
        }
        break;
    }
    memset(pass, 0, sizeof pass), memset(trust, 0, sizeof trust);

    if (json_str(reply, "error_message", message, sizeof message) && message[0])
    {
        /* its lines (\r\n) and other control characters as single spaces: the message is shown on
         * one line, in the log and on the sign-in screen */
        size_t o = 0;
        for (const char* p = message; *p; ++p)
            if ((unsigned char)*p < 0x20 || *p == ' ')
            {
                if (o && message[o - 1] != ' ')
                    message[o++] = ' ';
            }
            else
                message[o++] = *p;
        while (o && message[o - 1] == ' ')
            --o;
        message[o] = 0;
        snprintf(err, errn, "the server says: %s", message);
        return 0;
    }
    long long result = 0, account = 0;
    if (!json_int(reply, "result", &result))
    {
        snprintf(err, errn, "the login server's reply has no result");
        return 0;
    }
    /* the results a login can get (LandSandBoat src/login/auth_session.h login_result, xiloader
     * src/command_handler.h handleLoginCommand) */
    switch (result)
    {
    case 1: /* LOGIN_SUCCESS */
        break;
    case 0: /* LOGIN_FAIL: an account whose status is not normal (auth_session.cpp, LOGIN_ATTEMPT) */
        snprintf(err, errn, "this account may not sign in (it is suspended or banned)");
        return 0;
    case 2: /* LOGIN_ERROR: the password, or the OTP of an account that has one */
        snprintf(err, errn, (l->otp && *l->otp) ? "invalid username, password or one-time code" : "invalid username or password");
        return 0;
    case 0x0A: /* LOGIN_ERROR_ALREADY_LOGGED_IN */
        snprintf(err, errn, "this account is already signed in");
        return 0;
    case 0x0B: /* LOGIN_ERROR_VERSION_UNSUPPORTED */
        snprintf(err, errn, "the server does not accept this loader version: check with the server which one it expects");
        return 0;
    case 0x13: /* LOGIN_ERROR_TRUST_TOKEN_INVALID: the saved token, sent without a code, was refused */
        trust_forget(l);
        snprintf(err, errn, "the server no longer trusts this computer: sign in with your one-time code");
        return 0;
    case 0x14: /* not LandSandBoat's: servers whose launchers hand out login_token */
        snprintf(err, errn, "the launch token is invalid or expired: get a new one from the server's launcher");
        return 0;
    default:
        snprintf(err, errn, "the login server answered %lld", result);
        return 0;
    }
    if (!json_int(reply, "account_id", &account))
    {
        snprintf(err, errn, "the login server sent no account id");
        return 0;
    }
    /* session_hash: 16 numbers (signed chars) */
    const char* p = json_find(reply, "session_hash");
    uint8_t hash[16];
    int k = 0;
    if (p && *p == '[')
        for (++p; k < 16 && *p && *p != ']';)
        {
            char* end;
            long v = strtol(p, &end, 10);
            if (end == p)
                break;
            hash[k++] = (uint8_t)v;
            p = end;
            while (*p == ',' || *p == ' ')
                p++;
        }
    if (k != 16)
    {
        snprintf(err, errn, "the login server sent no session hash");
        return 0;
    }
    trust_save(l, reply);
    *account_out = account;
    memcpy(hash_out, hash, 16);
    if (adopted && l->version_used)
        snprintf(l->version_used, 24, "%d.%d.%d", version[0], version[1], version[2]);
    return 1;
}

int lsb_login(const LsbLogin* l, char* err, size_t errn)
{
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    long long account = 0;
    uint8_t hash[16];
    int version[3];
    const char* v = l->version && *l->version ? l->version : LSB_LOADER_VERSION;
    if (!lsb_parse_version(v, version))
    {
        snprintf(err, errn, "the loader version \"%s\" is not major.minor.patch", v);
        return 0;
    }
    if (l->version_used)
        l->version_used[0] = 0;
    if (session_from_env(&account, hash))
        fprintf(stderr, "[lsb] signing in with the launcher's session for account %lld\n", account);
    else if (!lsb_auth(l, version, &account, hash, err, errn))
        return 0;
    /* The lobby's protocol follows the loader version: from 3 on, the data and view ports speak TLS */
    int lobby_tls = version[0] >= 3;
#if defined(LSB_LOBBY_TLS)
    if (lobby_tls && !relay_start(l->server, l->view_port, err, errn))
        return 0;
#else
    if (lobby_tls)
    {
        snprintf(err, errn, "this server needs loader %d.%d.x, whose lobby is TLS, and this build has no TLS lobby", version[0], version[1]);
        return 0;
    }
#endif

    /* the data connection, answered for the rest of the run */
    memset(&g_data, 0, sizeof g_data);
    g_data.account = (uint32_t)account, g_data.server = l->server;
    memcpy(g_data.hash, hash, 16);
    md5(hash, 16, g_data.key_value);
#if defined(LSB_LOBBY_TLS)
    if (lobby_tls)
    {
        g_data.tls = (TlsConn*)malloc(sizeof *g_data.tls);
        if (!g_data.tls || !tls_open(g_data.tls, l->server, l->data_port, err, errn))
        {
            free(g_data.tls);
            return 0;
        }
        /* non-blocking, as the relay's: data_thread sleeps between reads, outside the TLS lock */
        if (!set_nonblocking(g_data.tls->s))
        {
            snprintf(err, errn, "the login data connection would not go non-blocking");
            tls_close(g_data.tls);
            free(g_data.tls);
            return 0;
        }
        g_data.tls->nonblocking = 1;
    }
    else
#endif
    {
        g_data.s = tcp_connect(l->server, l->data_port, 0, err, errn);
        if (g_data.s == SOCK_BAD)
            return 0;
    }
    uint8_t first[28] = { 0xFE };
    memcpy(first + 12, hash, 16);
    if (!data_send(&g_data, first, sizeof first) || !plat_thread_start(data_thread, &g_data))
    {
        snprintf(err, errn, "the login data connection failed");
#if defined(LSB_LOBBY_TLS)
        if (g_data.tls)
        {
            tls_close(g_data.tls);
            free(g_data.tls);
        }
        else
#endif
            sock_close(g_data.s);
        return 0;
    }

    ws2_set_lobby_session(hash, l->data_port, l->view_port);
#if defined(LSB_LOBBY_TLS)
    if (!lobby_tls)
        ws2_set_lobby_relay(0);
#endif
    gamecore_set_session(g_data.key_value);
    char cmd[64];
    snprintf(cmd, sizeof cmd, " /game eAZcFcB -net 3 -port %u", l->view_port);
    gamecore_set_cmdline(cmd);
    fprintf(stderr, "[lsb] signed in to LSB as %s (account %lld)\n", l->user, account);
    return 1;
}
