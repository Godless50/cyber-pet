/*
 * ESP-IDF (v5.5.1) implementation of cph_transport_t on esp_http_client + esp-tls with the
 * certificate bundle (esp_crt_bundle_attach). Only bundled IDF components are used.
 *
 * Connection reuse: one esp_http_client handle per scheme://host:port (up to
 * CPH_ESP_MAX_CONNECTIONS), so consecutive requests to the same provider reuse the TCP + TLS session
 * (HTTP/1.1 keep-alive handled by esp_http_client_perform: it keeps the socket when the server allows
 * it and closes it otherwise). That saves the TCP and TLS handshakes (several round trips plus the
 * ECDHE / certificate-chain work on the P4) on every reply after the first. Safety rules:
 *   - a handle is torn down (esp_http_client_cleanup) after any transport error, timeout, response
 *     overflow or an over-long call, so a broken / half-read connection is never reused;
 *   - a request that fails on a reused connection before any status line (typical for a server-side
 *     idle close) is retried once on a fresh connection if time is left;
 *   - redirects are never followed (disable_auto_redirect) and esp_http_client's own 401 retry is
 *     disabled (max_authorization_retries = -1), so the key goes only to the configured host.
 *
 * Timeouts: esp_http_client's timeout_ms is per socket operation. The transport sets it to the
 * remaining per-call budget before each request and reports CPH_TR_TIMEOUT when the call took longer
 * than req->timeout_ms; a server that keeps trickling bytes can therefore stretch one call beyond the
 * budget by at most one socket timeout per received chunk - the harness then still enforces its total
 * deadline on the next attempt. (Streaming / async mode would allow a hard wall-clock cut; see
 * cph_transport.h.)
 *
 * Secrets: header values are passed to esp_http_client_set_header (which copies them into the
 * handle) and deleted from the handle right after the call. IDF does not zero freed heap, so the
 * key's bytes may remain in freed heap until reused (accepted risk, ADR-017: the key is in flash
 * anyway). Header values are never logged by this component.
 *
 * Streamed requests (req->body_read or resp->on_chunk set, used by STT uploads and TTS audio) go
 * through esp_http_client_open / write / fetch_headers / read on the same cached handle and the
 * connection is closed afterwards (no reuse: the low-level API leaves the handle in a state that
 * esp_http_client_perform would not reset). Here the timeout IS a hard wall-clock limit: it is checked
 * between reads.
 *
 * Not thread-safe: one transport instance per harness task.
 */
#ifndef CPH_ESP_TRANSPORT_H
#define CPH_ESP_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "cph_transport.h"
#include "esp_err.h"
#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_ESP_MAX_CONNECTIONS 4
#define CPH_ESP_HOST_KEY_MAX 96

typedef struct {
    bool keep_alive;     /* reuse connections per host, default true */
    int rx_buffer_size;  /* esp_http_client buffer_size, default 2048 */
    int tx_buffer_size;  /* esp_http_client buffer_size_tx (request line + headers), default 2048 */
    const char *user_agent; /* default "cyberpet-harness/1" */
} cph_esp_transport_config_t;

typedef struct {
    esp_http_client_handle_t handle;
    char host_key[CPH_ESP_HOST_KEY_MAX]; /* "https://api.anthropic.com:443" */
    uint32_t requests;                   /* completed requests on this handle */
    uint32_t last_used;                  /* LRU tick */
} cph_esp_conn_t;

typedef struct {
    cph_esp_transport_config_t cfg;
    cph_esp_conn_t conn[CPH_ESP_MAX_CONNECTIONS];
    uint32_t tick;
    /* per-call state shared with the event handler */
    cph_http_response_t *resp;
    bool got_data;
    bool manual;   /* streamed request in progress: body bytes are read by esp_post, not the event handler */
    char io[1024]; /* streamed request / response pieces */
} cph_esp_transport_t;

void cph_esp_transport_config_defaults(cph_esp_transport_config_t *cfg);
esp_err_t cph_esp_transport_init(cph_esp_transport_t *t, const cph_esp_transport_config_t *cfg);
/* Closes and frees every cached connection. */
void cph_esp_transport_deinit(cph_esp_transport_t *t);
/* Interface for cph_harness_config_t.transport. */
cph_transport_t cph_esp_transport_iface(cph_esp_transport_t *t);
/* Monotonic millisecond clock (esp_timer) for cph_harness_config_t.clock. */
cph_clock_t cph_esp_clock(void);

#ifdef __cplusplus
}
#endif

#endif
