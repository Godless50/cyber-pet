/*
 * cph_transport - the only I/O the harness core does: one blocking HTTPS POST.
 *
 * Implementations: components/cp_harness_esp (esp_http_client), tools/cph_cli (system curl),
 * host tests (scripted fake). The core never sees sockets or TLS.
 *
 * Contract for post():
 *   - Sends req->body (req->body_len bytes) to req->url with exactly the given headers.
 *   - Must not follow redirects (the auth header would leak to the redirect target).
 *   - Must give up after about req->timeout_ms and return CPH_TR_TIMEOUT.
 *   - Writes the response body into resp->body (capacity resp->body_cap, set by the caller), always
 *     NUL-terminated, at most body_cap - 1 bytes. If the server sent more, the excess is discarded and
 *     resp->truncated is set. resp->body_len excludes the terminator.
 *   - resp->http_status is the HTTP status (0 if no status line was received).
 *   - resp->elapsed_ms is the wall time of the call as measured by the transport (informational; the
 *     harness measures latency with its own clock).
 *   - resp->retry_after_ms is the Retry-After response header in ms (0 if absent or unparseable).
 *   - Must never log header values marked `secret`.
 *   - The return value equals resp->err.
 *
 * Streaming (not implemented in this version, the interface is designed not to preclude it):
 *   a later version adds an optional member
 *       cph_transport_err_t (*post_stream)(void *ctx, const cph_http_request_t *req,
 *                                          bool (*on_chunk)(void *user, const char *data, size_t len),
 *                                          void *user, cph_http_response_t *resp);
 *   that delivers body bytes as they arrive (SSE for Anthropic `"stream": true`, for OpenAI-compatible
 *   `"stream": true`). NULL keeps today's behaviour, so existing transports stay valid. Adapters gain an
 *   incremental event parser; the harness would feed `speech_ru` to TTS as soon as the field is closed
 *   (that is why the schema orders mood / eye colour / sfx / speech first). Request building, the
 *   contract validator and the fallback policy do not change.
 */
#ifndef CPH_TRANSPORT_H
#define CPH_TRANSPORT_H

#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CPH_TR_OK = 0,
    CPH_TR_TIMEOUT = 1,  /* no complete response within timeout_ms */
    CPH_TR_CONNECT = 2,  /* DNS / TCP connect failed */
    CPH_TR_TLS = 3,      /* TLS handshake / certificate verification failed */
    CPH_TR_IO = 4,       /* connection dropped mid-request, malformed HTTP */
    CPH_TR_NO_MEM = 5,   /* transport could not allocate its own resources */
    CPH_TR_BAD_ARG = 6   /* invalid request (bad URL, header with CR/LF, ...) */
} cph_transport_err_t;

typedef struct {
    const char *url;
    const cph_header_t *headers;
    size_t header_count;
    const char *body;
    size_t body_len;
    uint32_t timeout_ms;
} cph_http_request_t;

typedef struct {
    cph_transport_err_t err;
    int http_status;
    char *body;      /* caller-provided */
    size_t body_cap; /* caller-provided, >= 1 */
    size_t body_len;
    bool truncated;
    uint32_t elapsed_ms;
    uint32_t retry_after_ms;
} cph_http_response_t;

typedef struct {
    cph_transport_err_t (*post)(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp);
    void *ctx;
} cph_transport_t;

const char *cph_transport_err_name(cph_transport_err_t e);

/* Helper for transports: parses a Retry-After value (delta-seconds only; HTTP-dates give 0). */
uint32_t cph_parse_retry_after_ms(const char *value, size_t len);

#ifdef __cplusplus
}
#endif

#endif
