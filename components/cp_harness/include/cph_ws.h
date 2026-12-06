/*
 * Minimal RFC 6455 WebSocket CLIENT over an abstract byte stream. Portable C99, no platform headers,
 * no allocation (all buffers live in cph_ws_t), single-threaded per connection.
 *
 * Supported: HTTP/1.1 upgrade with a random 16-byte Sec-WebSocket-Key (injected RNG) and verification
 * of Sec-WebSocket-Accept (SHA-1 + base64, implemented here); client->server masking; text, binary,
 * continuation frames; fragmented messages; 7/16/64-bit lengths with a hard maximum message size;
 * ping -> pong; close handshake with status codes; protocol violations answered with close 1002 /
 * 1007 / 1009. NOT supported (by design): extensions (permessage-deflate), subprotocols, redirects.
 * A server response that selects an extension or subprotocol is rejected.
 */
#ifndef CPH_WS_H
#define CPH_WS_H

#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- byte stream (TCP or TLS) ---- */

typedef enum {
    CPH_ST_OK = 0,
    CPH_ST_TIMEOUT = 1, /* nothing read / written within the timeout */
    CPH_ST_CLOSED = 2,  /* peer closed the connection (EOF) */
    CPH_ST_CONNECT = 3, /* DNS / TCP connect failed */
    CPH_ST_TLS = 4,     /* TLS handshake / certificate failure */
    CPH_ST_IO = 5,      /* other I/O error */
    CPH_ST_BAD_ARG = 6
} cph_stream_err_t;

/*
 * connect(): opens host:port, TLS (with certificate verification against the host name) when tls.
 * read(): blocks at most timeout_ms; OK with 1..cap bytes in *got, TIMEOUT with *got = 0, CLOSED on EOF.
 * write(): writes at most len bytes, blocks at most timeout_ms; OK with 1..len in *written (partial
 *   writes allowed), TIMEOUT if nothing could be written.
 * close(): releases the connection (idempotent).
 */
typedef struct {
    cph_stream_err_t (*connect)(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms);
    cph_stream_err_t (*read)(void *ctx, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms);
    cph_stream_err_t (*write)(void *ctx, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms);
    void (*close)(void *ctx);
    void *ctx;
} cph_stream_t;

/* Random bytes (masking keys, Sec-WebSocket-Key). Use a CSPRNG on the device (esp_fill_random). */
typedef struct {
    void (*fill)(void *ctx, uint8_t *buf, size_t n);
    void *ctx;
} cph_rng_t;

/* ---- primitives (exposed for tests) ---- */

void cph_sha1(const uint8_t *data, size_t len, uint8_t out[20]);
/* Standard base64 with padding; returns output length (excl. NUL) or 0 if cap is too small. */
size_t cph_base64_encode(const uint8_t *in, size_t len, char *out, size_t cap);
/* Sec-WebSocket-Accept for a key (base64 of SHA-1(key + RFC 6455 GUID)), 28 chars + NUL. */
void cph_ws_accept_for_key(const char *key, char out[29]);

/* ---- incremental frame parser (server -> client direction) ---- */

#define CPH_WS_MAX_MESSAGE_BYTES 32768u

typedef enum {
    CPH_WSP_NEED_MORE = 0,
    CPH_WSP_TEXT,
    CPH_WSP_BINARY,
    CPH_WSP_PING,
    CPH_WSP_PONG,
    CPH_WSP_CLOSE,
    CPH_WSP_ERROR
} cph_wsp_event_t;

typedef struct {
    uint8_t hdr[14];
    size_t hdr_len;
    uint8_t opcode;
    bool fin;
    uint64_t payload_len;
    uint64_t payload_got;
    bool in_message;
    uint8_t msg_opcode;
    uint8_t *msg; /* message buffer */
    size_t msg_cap;
    size_t msg_len;
    uint8_t ctl[125];
    size_t ctl_len;
    uint16_t close_code;  /* received close code (1005 = none) */
    uint16_t error_code;  /* close code we must send after CPH_WSP_ERROR (1002, 1007, 1009) */
    /* streaming sink (optional): data payload bytes go to on_data as they arrive instead of msg; msg_len
     * then counts the bytes delivered; a message may be up to stream_cap bytes; TEXT is UTF-8-validated
     * incrementally */
    void (*on_data)(void *user, const uint8_t *data, size_t len);
    void *data_user;
    uint64_t stream_cap;
    uint64_t stream_len;
    uint8_t u8_need;      /* incremental UTF-8: continuation bytes still expected */
    uint8_t u8_lo, u8_hi; /* allowed range of the next continuation byte */
} cph_ws_parser_t;

void cph_ws_parser_init(cph_ws_parser_t *p, uint8_t *msg_buf, size_t msg_cap);
/*
 * Consumes bytes until one event is complete or the input is exhausted (*consumed tells how many).
 * Data events: the message is msg[0..msg_len). Control events: ctl[0..ctl_len). After CPH_WSP_ERROR
 * the parser must not be fed again.
 */
cph_wsp_event_t cph_ws_parser_feed(cph_ws_parser_t *p, const uint8_t *data, size_t len, size_t *consumed);

/* Switches data messages to streaming delivery (see cph_ws_parser_t.on_data); on_data NULL switches back. */
void cph_ws_parser_set_sink(cph_ws_parser_t *p, void (*on_data)(void *user, const uint8_t *data, size_t len),
                            void *user, uint64_t max_message);

/* Builds one masked client frame header (2..14 bytes); returns its length. */
size_t cph_ws_frame_header(uint8_t out[14], uint8_t opcode, bool fin, uint64_t len, const uint8_t mask[4]);

/* ---- client ---- */

#define CPH_WS_OP_CONT 0x0u
#define CPH_WS_OP_TEXT 0x1u
#define CPH_WS_OP_BINARY 0x2u
#define CPH_WS_OP_CLOSE 0x8u
#define CPH_WS_OP_PING 0x9u
#define CPH_WS_OP_PONG 0xAu

typedef enum {
    CPH_WS_OK = 0,
    CPH_WS_TIMEOUT,     /* no complete message within the timeout (connection still fine) */
    CPH_WS_CLOSED,      /* the server closed the connection (code in ws->close_code) */
    CPH_WS_HANDSHAKE,   /* upgrade refused (ws->http_status) or response invalid (bad accept, ...) */
    CPH_WS_PROTOCOL,    /* protocol violation by the server (we sent close 1002/1007/1009) */
    CPH_WS_IO,          /* stream error / unexpected EOF */
    CPH_WS_CONNECT,     /* stream connect failed (DNS / TCP) */
    CPH_WS_TLS,         /* TLS failure */
    CPH_WS_BAD_ARG
} cph_ws_err_t;

const char *cph_ws_err_name(cph_ws_err_t e);

typedef enum { CPH_WSS_IDLE = 0, CPH_WSS_OPEN, CPH_WSS_CLOSING, CPH_WSS_CLOSED } cph_ws_state_t;

typedef struct {
    uint8_t type; /* CPH_WS_OP_TEXT / CPH_WS_OP_BINARY */
    const uint8_t *data; /* valid until the next cph_ws_recv */
    size_t len;
} cph_ws_message_t;

typedef struct {
    cph_stream_t stream;
    cph_rng_t rng;
    cph_clock_t clock;
    cph_ws_state_t state;
    cph_ws_parser_t parser;
    uint8_t msg[CPH_WS_MAX_MESSAGE_BYTES];
    size_t max_message;
    uint8_t rx[2048];
    size_t rx_pos, rx_len;
    uint8_t tx[1024];
    char hs[2048]; /* handshake request / response scratch */
    int http_status;
    uint16_t close_code;
    bool close_sent;
    uint32_t handshake_ms;
    uint8_t tx_partial; /* internal: a frame is partly on the wire */
    bool (*read_gate)(void *user); /* optional: false = do not read the stream now (back-pressure) */
    void *gate_user;
} cph_ws_t;

/*
 * Connects the stream and performs the upgrade (GET path_query) within timeout_ms. extra_headers are
 * added to the upgrade request (e.g. "Authorization: Token ..."); their values are never stored after
 * the call (the scratch is wiped). max_message <= CPH_WS_MAX_MESSAGE_BYTES (0 = maximum).
 */
cph_ws_err_t cph_ws_connect(cph_ws_t *ws, cph_stream_t stream, cph_rng_t rng, cph_clock_t clock, const char *host,
                            uint16_t port, bool tls, const char *path_query, const cph_header_t *extra_headers,
                            size_t extra_count, size_t max_message, uint32_t timeout_ms);
/*
 * Sends one unfragmented, masked message (TEXT or BINARY). Returns within timeout_ms plus one stream
 * write slice. A frame that could not be written completely in time (even if the stream reported that
 * nothing was accepted: a TLS layer may hold part of a record) drops the connection: CPH_WS_IO. There is
 * no retryable "busy" result.
 */
cph_ws_err_t cph_ws_send(cph_ws_t *ws, uint8_t opcode, const uint8_t *data, size_t len, uint32_t timeout_ms);
/* Waits up to timeout_ms (plus one stream read slice) for the next data message; answers pings, skips
 * pongs (at most 64 control frames per call), handles close. */
cph_ws_err_t cph_ws_recv(cph_ws_t *ws, cph_ws_message_t *m, uint32_t timeout_ms);
/* Streaming receive (large messages, e.g. base64 audio): payload bytes of every data message go to
 * on_data while they arrive (no copy into ws->msg, so max_message may exceed CPH_WS_MAX_MESSAGE_BYTES:
 * a message longer than max_message is a 1009 protocol error). cph_ws_recv then returns at the END of a
 * message with m->data = NULL and m->len = its total length. */
void cph_ws_set_stream_sink(cph_ws_t *ws, void (*on_data)(void *user, const uint8_t *data, size_t len), void *user,
                            uint64_t max_message);
/* Back-pressure: before every stream read cph_ws_recv asks gate(user); false -> it returns
 * CPH_WS_TIMEOUT without reading (bytes stay in the socket, TCP flow control slows the server). */
void cph_ws_set_read_gate(cph_ws_t *ws, bool (*gate)(void *user), void *user);
/* Close handshake (send close code, wait for the server's close up to timeout_ms), then closes the stream. */
cph_ws_err_t cph_ws_close(cph_ws_t *ws, uint16_t code, uint32_t timeout_ms);
/* Drops the connection without a handshake. */
void cph_ws_abort(cph_ws_t *ws);

#ifdef __cplusplus
}
#endif

#endif
