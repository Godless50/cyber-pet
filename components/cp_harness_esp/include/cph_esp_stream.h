/*
 * cph_stream_t (byte stream for cph_http1 and the WebSocket client) on ESP-IDF: lwIP sockets + esp-tls
 * (mbedTLS) with the certificate bundle, and a cph_rng_t on the hardware RNG (esp_fill_random).
 *
 * Why esp-tls and not tcp_transport / esp_websocket_client: esp_websocket_client is a managed component
 * (registry blocked) and the portable clients are host-tested; esp-tls gives TLS + certificate-bundle
 * verification, while every blocking step is done (or bounded) here.
 *
 * connect() is the host-tested core state machine cph_conn_connect (cph_conn.h); this file only supplies
 * the thin platform operations (lwIP DNS, sockets, select, one mbedTLS handshake step). Guarantees
 * (review M5 + review 3 #1 / #3 / #7, verified against the IDF 5.5 sources):
 *   - The socket is NON-BLOCKING for its whole life. mbedtls_ssl_read / write / handshake never wait on
 *     the network: they return WANT_READ / WANT_WRITE. read() / write() return within timeout_ms plus the
 *     CPU time of one mbedTLS operation.
 *   - DNS with a deadline: lwIP dns_gethostbyname (callback API, started in the tcpip thread). The query
 *     cannot be cancelled, so it runs in a slot of a MODULE-OWNED static pool (CPH_DNS_SLOTS slots, never
 *     freed, a portMUX critical section around every shared field): the lwIP callback carries only a
 *     token (slot + generation), never a pointer into a stream object, and writes only into its slot. A
 *     stream object may therefore be freed / reused right after connect() returned, whatever the
 *     resolver does later. Lookups for different hosts never wait for each other; when every slot is
 *     busy the lookup fails at once (falling back to the last address that worked for the host).
 *   - TCP connect waits for writability only; the TLS handshake is driven one mbedTLS step at a time
 *     and waits for exactly the direction mbedTLS asked for (WANT_READ -> readable, WANT_WRITE ->
 *     writable; never "either", which returned at once on a writable socket and spun). Whole connect:
 *     <= timeout_ms + one slice + the CPU time of one handshake step (ECDHE / certificate verification,
 *     typically 50..300 ms on the P4 [НЕ ИЗМЕРЕНО]). SNI and certificate verification use the host name
 *     (esp_tls_cfg_t.common_name), never the IP.
 *   - Plain TCP (tls = false, local tests only): EAGAIN / EWOULDBLOCK are CPH_ST_TIMEOUT (review L4).
 *   - write() offers at most 1024 bytes per call; after TIMEOUT the caller offers the same data again
 *     (mbedTLS' rule after WANT_WRITE; cph_http1 does, cph_ws aborts the connection instead).
 */
#ifndef CPH_ESP_STREAM_H
#define CPH_ESP_STREAM_H

#include "cph_conn.h"
#include "cph_ws.h"
#include "esp_tls.h"
#include "lwip/ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_ESP_STREAM_SLICE_MS 100u
#define CPH_ESP_HOST_MAX CPH_CONN_HOST_MAX

typedef struct {
    esp_tls_t *tls; /* NULL for plain TCP */
    int fd;
    bool fd_in_tls; /* the socket belongs to tls (closed by esp_tls_conn_destroy) */
    bool is_tls;
    uint32_t io_slice_ms; /* longest single select() wait inside connect, default CPH_ESP_STREAM_SLICE_MS */
    cph_conn_cache_t cache; /* last address that worked (owned by this object, connecting task only) */
    cph_conn_stats_t last;  /* statistics of the last connect */
    /* internal: TLS handshake state of the current connect */
    esp_tls_cfg_t tls_cfg;
    const char *tls_host;
    uint16_t tls_port;
    bool tls_first_step;
} cph_esp_stream_t;

void cph_esp_stream_init(cph_esp_stream_t *s);
cph_stream_t cph_esp_stream_iface(cph_esp_stream_t *s);
cph_rng_t cph_esp_rng(void);
/* DNS pool counters (exhausted / late / stale answers), for diagnostics */
const cph_dns_pool_t *cph_esp_dns_pool(void);

#ifdef __cplusplus
}
#endif

#endif
