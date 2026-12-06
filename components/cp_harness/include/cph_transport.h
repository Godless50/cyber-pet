/*
 * cph_transport - the only I/O the harness core does: one blocking HTTPS POST.
 *
 * Implementations: cph_http1 (portable HTTP/1.1 over a cph_stream_t; on the device over esp-tls,
 * components/cp_harness_esp), tools/cph_cli (system curl), host tests (scripted fake). The harness
 * logic never sees sockets or TLS.
 *
 * Contract for post():
 *   - Sends req->body (req->body_len bytes) to req->url with exactly the given headers.
 *   - Must not follow redirects (the auth header would leak to the redirect target).
 *   - Must give up after about req->timeout_ms and return CPH_TR_TIMEOUT (cph_http1: at most one I/O
 *     slice later).
 *   - Any response with a status line is CPH_TR_OK + http_status (401 / 429 / 5xx are statuses, not
 *     transport errors); a body that ends before it is complete is CPH_TR_IO.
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
 * Binary / streamed bodies (added for speech; the LLM path leaves the new fields zeroed):
 *   - req->body_read != NULL: the transport pulls exactly req->body_len bytes from it (in pieces of any
 *     size) instead of reading req->body; used for audio uploads that do not sit in one buffer. The
 *     callback returns the number of bytes written into buf (0 < n <= cap), or 0 on a source error
 *     (the transport then fails with CPH_TR_IO).
 *   - resp->on_chunk != NULL: for a 2xx status the body is delivered to on_chunk as it arrives (any
 *     chunk sizes, including odd byte counts) and NOT copied into resp->body; resp->body_len counts the
 *     delivered bytes. For a non-2xx status the body still goes into resp->body (error parsing).
 *     on_chunk returning false aborts the transfer (CPH_TR_ABORTED).
 *   - req->stall_timeout_ms != 0: no response byte for that long -> CPH_TR_TIMEOUT.
 *   The LLM token stream (SSE) uses the same on_chunk delivery (cph_harness_ask_stream). A transport
 *   must be re-entrant across INSTANCES: the streaming dialogue runs a TTS request on a second instance
 *   from inside the LLM request's on_chunk.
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
    CPH_TR_BAD_ARG = 6,  /* invalid request (bad URL, header with CR/LF, ...) */
    CPH_TR_ABORTED = 7   /* on_chunk asked to stop */
} cph_transport_err_t;

#define CPH_HTTP_REQ_MAGIC 0x52513033u
#define CPH_HTTP_RESP_MAGIC 0x52533033u

/* cph_http_request_init() / cph_http_response_init() are MANDATORY (review 3 #13): they zero every
 * optional field (callbacks, limits) and set the guard every transport checks (CPH_TR_BAD_ARG without). */
typedef struct {
    uint32_t magic; /* set by cph_http_request_init */
    const char *url;
    const cph_header_t *headers;
    size_t header_count;
    const char *body;
    size_t body_len;
    uint32_t timeout_ms;
    /* optional pull source for the body (see above); NULL = use body */
    size_t (*body_read)(void *user, char *buf, size_t cap);
    void *body_user;
    /* optional: a streamed (on_chunk) response that delivers no byte for this long fails with
     * CPH_TR_TIMEOUT even if timeout_ms is not reached yet (0 = no stall limit) */
    uint32_t stall_timeout_ms;
    /* optional absolute cap (clock value of the transport's clock, 0 = none): the call ends by then,
     * callback time INCLUDED (timeout_ms counts network time only) - the turn cap of the dialogue */
    uint32_t abs_deadline_at;
} cph_http_request_t;

typedef struct {
    uint32_t magic; /* set by cph_http_response_init */
    cph_transport_err_t err;
    int http_status;
    char *body;      /* caller-provided */
    size_t body_cap; /* caller-provided, >= 1 */
    size_t body_len;
    bool truncated;
    uint32_t elapsed_ms;
    uint32_t retry_after_ms;
    /* optional streamed delivery of a 2xx body (see above); NULL = buffer into body */
    bool (*on_chunk)(void *user, const char *data, size_t len);
    void *chunk_user;
    /* optional: called (with chunk_user) while the transport waits for response bytes, at most once per
     * I/O slice; time spent in it is excluded from timeout_ms / stall like on_chunk time. Used to pump a
     * TTS socket while the LLM stream is quiet. NULL = none. */
    void (*on_idle)(void *user);
} cph_http_response_t;

typedef struct {
    cph_transport_err_t (*post)(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp);
    void *ctx;
} cph_transport_t;

const char *cph_transport_err_name(cph_transport_err_t e);

void cph_http_request_init(cph_http_request_t *r);
/* body / body_cap: the caller's buffer for a buffered body (>= 1 byte) */
void cph_http_response_init(cph_http_response_t *r, char *body, size_t body_cap);
/* For transports: both structs were initialised with the functions above. */
bool cph_http_initialised(const cph_http_request_t *req, const cph_http_response_t *resp);

/* Helper for transports: parses a Retry-After value (delta-seconds only; HTTP-dates give 0). */
uint32_t cph_parse_retry_after_ms(const char *value, size_t len);

#ifdef __cplusplus
}
#endif

#endif
