/*
 * cph_stream_t for the host CLI: TCP (getaddrinfo + non-blocking connect with timeout) and TLS through
 * OpenSSL (system trust store, SNI, host name verification with SSL_set1_host). Proxies are NOT
 * supported: the live WebSocket path needs direct access to the provider host (the REST paths go
 * through curl and therefore honour HTTPS_PROXY).
 */
#ifndef CPH_OSSL_STREAM_H
#define CPH_OSSL_STREAM_H

#include "cph_ws.h"

typedef struct {
    int fd;
    void *ctx; /* SSL_CTX * */
    void *ssl; /* SSL * */
    char last_error[160];
} ossl_stream_t;

void ossl_stream_init(ossl_stream_t *s);
cph_stream_t ossl_stream_iface(ossl_stream_t *s);
void ossl_stream_free(ossl_stream_t *s);
/* RNG from OpenSSL (RAND_bytes). */
cph_rng_t ossl_rng(void);

#endif
