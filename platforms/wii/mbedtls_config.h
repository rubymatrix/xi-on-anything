/*
 * TF-PSA-Crypto's and mbedtls' user configuration for the Wii build. The
 * build sets it for mbedtls and for the code that includes its headers.
 * libogc is neither Unix nor Windows, so time and entropy come from
 * mbedtls_wii.c, and host/signin/lsb_login.c passes its own socket calls.
 */
#undef MBEDTLS_NET_C
#undef MBEDTLS_PSA_BUILTIN_GET_ENTROPY
#define MBEDTLS_PSA_DRIVER_GET_ENTROPY
#define MBEDTLS_PLATFORM_MS_TIME_ALT
