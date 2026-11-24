/*
 * cph_stream_t (byte stream for cph_http1 and the WebSocket client) on ESP-IDF: lwIP sockets + esp-tls
 * (mbedTLS) with the certificate bundle, and a cph_rng_t on the hardware RNG (esp_fill_random).
 *
 * Why esp-tls and not tcp_transport / esp_websocket_client: esp_websocket_client is a managed component
 * (registry blocked) and the portable clients are host-tested; esp-tls gives TLS + certificate-bundle
 * verification, while every blocking step is done (or bounded) here.
 *
 * What is guaranteed (review M5, verified against the IDF 5.5 sources):
 *   - The socket is NON-BLOCKING for its whole life. mbedtls_ssl_read / write / handshake therefore never
 *     wait on the network: they return WANT_READ / WANT_WRITE (-> CPH_ST_TIMEOUT or "continue") instead of
 *     looping over blocking recv() calls (mbedtls' fetch_input loops across recv calls; with a blocking
 *     socket one read could take record_size x SO_RCVTIMEO when bytes trickle). All waiting is select()
 *     with min(remaining, timeout) - so read() / write() return within timeout_ms plus the CPU time of one
 *     mbedTLS operation (decrypting one record; no network wait inside).
 *   - connect(): DNS with a deadline (lwIP dns_gethostbyname, callback API, started in the tcpip thread;
 *     getaddrinfo ignores timeouts), falling back to the last address that worked for the same host; our
 *     own non-blocking TCP connect with select(); the TLS handshake driven step by step through
 *     esp_tls_conn_new_async on the connected socket, select() between steps, the deadline checked before
 *     every step. Whole connect: <= timeout_ms + the CPU time of one handshake step (ECDHE / certificate
 *     verification, typically 50..300 ms on the P4 [НЕ ИЗМЕРЕНО]). SNI and certificate verification use
 *     the host name (esp_tls_cfg_t.common_name), never the IP.
 *   - Plain TCP (tls = false, local tests only): EAGAIN / EWOULDBLOCK are CPH_ST_TIMEOUT (review L4).
 *   - write() offers at most 1024 bytes per call; after TIMEOUT the caller offers the same data again
 *     (mbedTLS' rule after WANT_WRITE; cph_http1 and cph_ws do).
 * A DNS answer that arrives after the deadline is written into this object (the query cannot be
 * cancelled in lwIP): the stream object must outlive its last connect() by the lwIP DNS timeout
 * (keep it static / in the long-lived app state, as the build-check app does).
 */
#ifndef CPH_ESP_STREAM_H
#define CPH_ESP_STREAM_H

#include "cph_ws.h"
#include "esp_tls.h"
#include "lwip/ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_ESP_STREAM_SLICE_MS 100u
#define CPH_ESP_HOST_MAX 128u

typedef struct {
    volatile int state; /* 0 idle, 1 pending, 2 resolved, 3 failed */
    ip_addr_t addr;
    char host[CPH_ESP_HOST_MAX];
} cph_esp_dns_t;

typedef struct {
    esp_tls_t *tls; /* NULL for plain TCP */
    int fd;
    bool fd_in_tls; /* the socket belongs to tls (closed by esp_tls_conn_destroy) */
    bool is_tls;
    uint32_t io_slice_ms; /* longest single select() wait inside connect, default CPH_ESP_STREAM_SLICE_MS */
    cph_esp_dns_t dns;
    bool cache_valid;     /* last address that worked */
    char cache_host[CPH_ESP_HOST_MAX];
    ip_addr_t cache_addr;
    uint32_t dns_cache_hits;
} cph_esp_stream_t;

void cph_esp_stream_init(cph_esp_stream_t *s);
cph_stream_t cph_esp_stream_iface(cph_esp_stream_t *s);
cph_rng_t cph_esp_rng(void);

#ifdef __cplusplus
}
#endif

#endif
