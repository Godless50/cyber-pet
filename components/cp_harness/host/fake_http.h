/*
 * Scripted fake HTTP/1.1 server behind a cph_stream_t, for cph_http1 tests. It reads each request
 * (head + Content-Length body), records it, and answers with the next scripted response bytes.
 * Clock: read / write timeouts advance *now by the timeout; read_advance_ms of waiting per chunk,
 * never more than the read's own timeout.
 */
#ifndef CPH_FAKE_HTTP_H
#define CPH_FAKE_HTTP_H

#include "cph_ws.h"

#define FH_MAX_RESP 16
#define FH_REQ_CAP (128u * 1024u)

typedef struct {
    const char *bytes; /* raw response (status line, headers, body) */
    size_t len;        /* 0 = strlen(bytes) */
    bool close_after;  /* server closes the connection after this response (EOF) */
    size_t drop_at;    /* > 0: EOF after this many bytes (connection cut mid-response) */
    size_t stall_at;   /* > 0: no more bytes after this many (reads time out forever) */
    bool no_answer;    /* the server reads the request and never answers */
    bool close_on_request; /* the server reads the request, then closes without a byte (it may have acted) */
    const char *after; /* unsolicited bytes that become readable once this response was delivered */
} fh_resp_t;

typedef struct {
    /* configuration */
    const fh_resp_t *script;
    size_t n;
    size_t read_chunk;           /* max bytes per read, 0 = pseudo-random 1..64 */
    uint32_t seed;
    uint32_t read_advance_ms;    /* the server needs this long per chunk (trickle): a read with a shorter
                                  * timeout waits only its timeout and returns TIMEOUT (like a socket) */
    uint32_t owed_ms;            /* internal: time still to wait for the current chunk */
    uint32_t *now;
    int connect_failures;        /* first N connects fail */
    cph_stream_err_t connect_err;/* with this error (default CPH_ST_CONNECT) */
    uint32_t connect_delay_ms;
    bool close_idle;             /* the server closes every connection right after a complete response,
                                    without telling the client (stale keep-alive) */
    bool write_block;            /* writes accept nothing (TIMEOUT after the timeout) */
    int write_fail_next;         /* the next N writes fail with CPH_ST_IO (connection broke while writing) */
    const char *junk;            /* unsolicited bytes pending (from fh_resp_t.after) */
    size_t write_chunk;          /* max bytes accepted per write, 0 = all */
    /* state */
    size_t next;
    bool connected, server_closed;
    const fh_resp_t *cur;
    size_t cur_pos, cur_len;
    char host[128];
    uint16_t port;
    bool tls;
    char req[FH_REQ_CAP];        /* all request bytes received on all connections */
    size_t req_len;
    size_t req_start;            /* start of the request being received */
    size_t requests;
    size_t connects, closes;
    uint32_t max_timeout_ms;     /* largest timeout any read / write was given */
    uint32_t max_connect_timeout_ms;
} fake_http_t;

void fh_init(fake_http_t *s, uint32_t *now, const fh_resp_t *script, size_t n);
cph_stream_t fh_stream(fake_http_t *s);
/* The k-th complete request (0-based) as a NUL-terminated copy in out; false if there is none. */
bool fh_request(const fake_http_t *s, size_t k, char *out, size_t cap);

#endif
