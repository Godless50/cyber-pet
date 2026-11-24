/*
 * cph_stream_t (byte stream for the WebSocket client) on ESP-IDF esp-tls with the certificate bundle,
 * and a cph_rng_t on the hardware RNG (esp_fill_random).
 *
 * Why esp-tls and not tcp_transport / esp_websocket_client: esp_websocket_client is a managed component
 * (registry blocked, and the portable cph_ws client is host-tested); esp-tls is bundled, gives
 * TLS + certificate-bundle verification + plain TCP behind one API, and its socket fd allows select()
 * based read / write timeouts. tcp_transport would add a layer without removing any code here.
 *
 * Timeouts: read() first drains bytes already decrypted inside mbedTLS (esp_tls_get_bytes_avail), then
 * waits with select() on the socket; a partial TLS record reported as WANT_READ counts as a timeout.
 */
#ifndef CPH_ESP_STREAM_H
#define CPH_ESP_STREAM_H

#include "cph_ws.h"
#include "esp_tls.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    esp_tls_t *tls;
    int fd;
    bool is_tls;
} cph_esp_stream_t;

void cph_esp_stream_init(cph_esp_stream_t *s);
cph_stream_t cph_esp_stream_iface(cph_esp_stream_t *s);
cph_rng_t cph_esp_rng(void);

#ifdef __cplusplus
}
#endif

#endif
