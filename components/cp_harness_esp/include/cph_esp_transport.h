/*
 * ESP-IDF (v5.5.1) implementation of cph_transport_t: the portable HTTP/1.1 client cph_http1
 * (components/cp_harness, host-tested) over cph_esp_stream (esp-tls with the certificate bundle,
 * esp_crt_bundle_attach). Only bundled IDF components are used.
 *
 * Why not esp_http_client (used up to review #1/#5/#6): esp_http_client_perform() turns a 401 into
 * ESP_FAIL (its auth handling), which the harness saw as a network error and retried; its socket is not
 * reachable through the public API, so per-operation receive / send timeouts could not be bounded (the
 * esp-tls SO_RCVTIMEO stayed at the whole budget); and a connection cut mid-body could pass as success.
 * cph_http1 fixes all three explicitly (see cph_http1.h):
 *   - every status line is returned as http_status + body (401, 429, 5xx); no redirects, no auth retry;
 *   - one deadline per call: every socket wait gets min(remaining, slice_ms); cph_esp_stream keeps the
 *     socket non-blocking (mbedTLS never waits on the network inside a call) and bounds DNS, TCP connect
 *     and the TLS handshake by the deadline (see cph_esp_stream.h), so post() returns at most one slice
 *     plus one mbedTLS operation's CPU time after req->timeout_ms (callback time excluded, cph_http1.h);
 *   - Content-Length / chunked / close-delimited framing; an incomplete body is CPH_TR_IO and the
 *     connection is dropped;
 *   - keep-alive: one connection per scheme://host:port in `connections` slots (LRU), reused only after
 *     a complete response; a stale idle connection gets one fresh retry (replayable bodies only).
 *
 * Secrets: the request head with the auth header is built in cph_http1's scratch buffer and wiped right
 * after it was written. mbedTLS encrypts it from that buffer; no copy is kept. Nothing is logged.
 *
 * Not thread-safe: one transport instance per task (the streaming dialogue uses two instances - LLM and
 * TTS - in the same task, see cph_dialog.h).
 */
#ifndef CPH_ESP_TRANSPORT_H
#define CPH_ESP_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "cph_esp_stream.h"
#include "cph_http1.h"
#include "cph_transport.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool keep_alive;             /* reuse connections per host, default true */
    uint32_t slice_ms;           /* longest single socket wait, default 100 (50..2000) */
    uint32_t connect_timeout_ms; /* cap for TCP connect + TLS handshake, default 8000 */
    const char *user_agent;      /* default "cyberpet-harness/1" */
    size_t connections;          /* connection slots 1..CPH_HTTP1_POOL_MAX, default 2 (each holds an
                                    mbedTLS context of ~40 KB while connected) */
} cph_esp_transport_config_t;

typedef struct {
    cph_esp_transport_config_t cfg;
    cph_esp_stream_t streams[CPH_HTTP1_POOL_MAX];
    cph_http1_pool_t pool;
} cph_esp_transport_t;

void cph_esp_transport_config_defaults(cph_esp_transport_config_t *cfg);
esp_err_t cph_esp_transport_init(cph_esp_transport_t *t, const cph_esp_transport_config_t *cfg);
/* Closes every connection. */
void cph_esp_transport_deinit(cph_esp_transport_t *t);
/* Interface for cph_harness_config_t.transport (and the STT / TTS chains). */
cph_transport_t cph_esp_transport_iface(cph_esp_transport_t *t);
/* Monotonic millisecond clock (esp_timer) for cph_harness_config_t.clock. */
cph_clock_t cph_esp_clock(void);

#ifdef __cplusplus
}
#endif

#endif
