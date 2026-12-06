/*
 * cph_http1 - portable HTTP/1.1 client implementing cph_transport_t over a cph_stream_t (TCP / TLS).
 * Used by the ESP-IDF transport (over esp-tls) and testable on the host with a scripted stream.
 *
 * Why not esp_http_client: its socket is not reachable through the public API, so the per-socket
 * receive / send timeouts cannot be bounded per operation, its perform() path turns a 401 into a
 * transport error (ESP_FAIL) instead of a status, and it gives no reliable "body complete" signal for
 * connection reuse. Here every rule is explicit:
 *
 *   - Status: every response with a status line is returned as http_status + body (401, 429, 5xx ...);
 *     transport errors are only connect / TLS / timeout / I/O / malformed HTTP. Redirects are never
 *     followed (3xx is just a status), there is no automatic auth retry.
 *   - Timeouts: req->timeout_ms bounds NETWORK time: connect, writing, and waiting for response bytes.
 *     Time spent inside resp->on_chunk is not counted (the deadline moves by it): a slow consumer (e.g. a
 *     TTS request made from the callback) can not turn a healthy server into a timeout. Every stream call
 *     gets min(remaining, slice_ms), so post() returns at most one slice (plus what the stream needs to
 *     honour its own timeout) after the network deadline. connect gets min(remaining,
 *     connect_timeout_ms). req->stall_timeout_ms: no response byte for that long while WAITING on the
 *     socket -> CPH_TR_TIMEOUT; buffered bytes are always consumed before a stall is declared, and
 *     callback time does not count.
 *   - Completeness: Content-Length / chunked (incl. trailers) / close-delimited bodies. A connection
 *     that ends before the body is complete is CPH_TR_IO (never reported as success).
 *   - Reuse: the connection is kept only after a complete response, with keep_alive configured, an
 *     HTTP/1.1 server that did not send "Connection: close" or an ambiguous Content-Length +
 *     Transfer-Encoding pair, and no truncation / abort / error. Any error drops it. Before reuse the
 *     connection must be younger than max_idle_ms and pass a zero-timeout liveness read (EOF, TLS
 *     close_notify or unexpected bytes -> a new connection is opened first). A request is repeated on a
 *     new connection ONLY if the reused connection failed while the request was being written (the
 *     server can not have a complete request); once fully written it is never sent again.
 *   - Framing rules: Transfer-Encoding must be exactly "chunked" (anything else, incl. "gzip, chunked",
 *     is CPH_TR_IO - we send no Accept-Encoding); whitespace between a header name and ':' -> CPH_TR_IO.
 *   - Writes: partial writes are continued from the same offset (TLS stacks require the same buffer
 *     after WANT_WRITE); a request that cannot be written completely before the deadline is
 *     CPH_TR_TIMEOUT and the connection is dropped (the server saw half a request).
 *   - Secrets: the request head (with the auth header) is built in a scratch buffer that is wiped
 *     right after it was written, also on every error path. Nothing is logged.
 *
 * A pool (cph_http1_pool_t) keeps one connection per scheme://host:port in up to CPH_HTTP1_POOL_MAX
 * slots (least recently used is closed), each with its own caller-provided stream.
 * Not thread-safe: one instance per task.
 */
#ifndef CPH_HTTP1_H
#define CPH_HTTP1_H

#include "cph_transport.h"
#include "cph_ws.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_HTTP1_HOST_MAX 128u
#define CPH_HTTP1_HEAD_MAX 4096u  /* request head incl. headers / one response header line */
#define CPH_HTTP1_RX_BYTES 2048u
#define CPH_HTTP1_IO_BYTES 1024u
#define CPH_HTTP1_MAX_HEADER_BYTES 16384u /* total response head */
#define CPH_HTTP1_POOL_MAX 4u

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    uint32_t slice_ms;           /* longest single blocking stream call, default 100 (50..2000) */
    uint32_t connect_timeout_ms; /* cap for connect + TLS handshake, default 8000 */
    bool keep_alive;             /* reuse the connection, default true */
    uint32_t max_idle_ms;        /* an idle connection older than this is not reused, default 4000 */
    const char *user_agent;      /* default "cyberpet-harness/1" */
} cph_http1_cfg_t;

typedef struct {
    cph_http1_cfg_t cfg;
    cph_stream_t stream;
    cph_clock_t clock;
    bool connected;
    char host[CPH_HTTP1_HOST_MAX];
    uint16_t port;
    bool tls;
    uint32_t requests_on_conn;
    uint32_t last_used;
    /* statistics */
    uint32_t connects, reuses, stale_retries, idle_expired, idle_dead;
    /* buffers */
    uint8_t rx[CPH_HTTP1_RX_BYTES];
    size_t rx_pos, rx_len;
    char head[CPH_HTTP1_HEAD_MAX]; /* request head (wiped after use) / response header line */
    char io[CPH_HTTP1_IO_BYTES];   /* body_read pieces */
} cph_http1_t;

void cph_http1_cfg_defaults(cph_http1_cfg_t *cfg);
/* cfg NULL = defaults. CPH_ERR_CONFIG for out-of-range values. */
cph_status_t cph_http1_init(cph_http1_t *c, const cph_http1_cfg_t *cfg, cph_stream_t stream, cph_clock_t clock);
/* Closes the connection (idempotent). */
void cph_http1_close(cph_http1_t *c);
/* The cph_transport_t of one connection (requests to another host close and reopen it). */
cph_transport_t cph_http1_transport(cph_http1_t *c);
/* One request (also usable directly). */
cph_transport_err_t cph_http1_post(cph_http1_t *c, const cph_http_request_t *req, cph_http_response_t *resp);

typedef struct {
    cph_http1_t conn[CPH_HTTP1_POOL_MAX];
    size_t count;
    uint32_t tick;
} cph_http1_pool_t;

/* streams[i] backs slot i (each its own TCP / TLS context); count 1..CPH_HTTP1_POOL_MAX. */
cph_status_t cph_http1_pool_init(cph_http1_pool_t *p, const cph_http1_cfg_t *cfg, const cph_stream_t *streams,
                                 size_t count, cph_clock_t clock);
void cph_http1_pool_close(cph_http1_pool_t *p);
cph_transport_t cph_http1_pool_transport(cph_http1_pool_t *p);

/* URL parsing (exposed for tests): http(s)://host[:port][/path][?query]. false if malformed. */
bool cph_http1_parse_url(const char *url, bool *tls, char *host, size_t host_cap, uint16_t *port, const char **path);

#ifdef __cplusplus
}
#endif

#endif
