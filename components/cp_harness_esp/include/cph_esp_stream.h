/*
 * cph_stream_t (byte stream for the WebSocket client) on ESP-IDF esp-tls with the certificate bundle,
 * and a cph_rng_t on the hardware RNG (esp_fill_random).
 *
 * Why esp-tls and not tcp_transport / esp_websocket_client: esp_websocket_client is a managed component
 * (registry blocked, and the portable cph_ws client is host-tested); esp-tls is bundled, gives
 * TLS + certificate-bundle verification + plain TCP behind one API, and its socket fd allows select()
 * based read / write timeouts. tcp_transport would add a layer without removing any code here.
 *
 * Timeouts (hard, review #6): read() first drains bytes already decrypted inside mbedTLS
 * (esp_tls_get_bytes_avail), then waits with select() for at most timeout_ms. The read that follows a
 * ready socket can still block inside mbedTLS while a TLS record arrives only partly; after connect the
 * socket's SO_RCVTIMEO / SO_SNDTIMEO are therefore set to io_slice_ms (esp-tls had set them to the
 * connect timeout), so such a read / a send into a full window gives up after one slice (WANT_READ /
 * WANT_WRITE -> CPH_ST_TIMEOUT, the TLS state stays consistent and the caller offers the same data
 * again). Every call returns within timeout_ms + io_slice_ms. write() offers at most 1024 bytes per
 * call (one TLS record fragment).
 * connect(): esp_tls_conn_new_sync checks its timeout between handshake steps and each step can block
 * one SO_RCVTIMEO (= its timeout) - it is given half of timeout_ms, so connect + handshake end within
 * about timeout_ms.
 */
#ifndef CPH_ESP_STREAM_H
#define CPH_ESP_STREAM_H

#include "cph_ws.h"
#include "esp_tls.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_ESP_STREAM_SLICE_MS 100u

typedef struct {
    esp_tls_t *tls;
    int fd;
    bool is_tls;
    uint32_t io_slice_ms; /* SO_RCVTIMEO / SO_SNDTIMEO after connect, default CPH_ESP_STREAM_SLICE_MS */
} cph_esp_stream_t;

void cph_esp_stream_init(cph_esp_stream_t *s);
cph_stream_t cph_esp_stream_iface(cph_esp_stream_t *s);
cph_rng_t cph_esp_rng(void);

#ifdef __cplusplus
}
#endif

#endif
