/*
 * Scripted fake byte stream acting as a WebSocket server for host tests. It decodes (unmasks) every
 * client frame, verifies masking, answers the upgrade automatically (correct Sec-WebSocket-Accept) or
 * with a scripted raw response, and pushes scripted server bytes on triggers.
 */
#ifndef CPH_FAKE_STREAM_H
#define CPH_FAKE_STREAM_H

#include "cph_ws.h"

#define FS_IN_CAP (256u * 1024u)
#define FS_OUT_CAP (1024u * 1024u)
#define FS_MAX_EVENTS 32
#define FS_TEXT_CAP 4096

typedef enum {
    FS_ON_HANDSHAKE = 0, /* right after the 101 response */
    FS_AFTER_AUDIO,      /* once the client has sent >= audio_bytes of binary payload */
    FS_ON_TEXT           /* when the client sends a text message containing `text_contains` */
} fs_trigger_t;

typedef struct {
    fs_trigger_t trig;
    size_t audio_bytes;
    const char *text_contains;
    const uint8_t *bytes; /* raw server bytes to queue (frames); may be NULL */
    size_t len;
    bool drop;            /* after queueing: the connection drops (EOF once drained, writes fail) */
} fs_event_t;

typedef struct {
    /* configuration */
    const char *handshake_override; /* raw HTTP response instead of the automatic 101 */
    int connect_failures;           /* first N connects fail with CPH_ST_CONNECT */
    size_t read_chunk;              /* max bytes per read; 0 = pseudo-random 1..64 */
    size_t write_chunk;             /* max bytes accepted per write; 0 = all */
    uint32_t seed;
    bool echo_close;                /* answer a client close with a close frame, then EOF */
    const fs_event_t *events;
    size_t nevents;
    uint32_t *now;                  /* fake clock advanced on read timeouts */
    uint32_t read_advance_ms;       /* the peer needs this long per chunk (a slow trickle); a read with a
                                       shorter timeout waits only its timeout and returns TIMEOUT */
    const uint8_t *flood;           /* when the queue is drained: re-queue these bytes (server flood) */
    size_t flood_len;
    unsigned flood_max;             /* ... at most this many times */
    unsigned flood_done;
    uint32_t connect_delay_ms;      /* clock advance per connect (TCP + TLS time) */
    bool write_block;               /* writes accept nothing (TIMEOUT after advancing the clock by the timeout) */
    size_t tls_partial;             /* TLS-style: the next write puts this many bytes on the wire but reports
                                       TIMEOUT with nothing written (a record held half-sent) */
    bool silent;                    /* after the handshake the peer reads everything and never sends a byte */
    /* state */
    uint32_t owed_ms;               /* trickle: time still to wait for the next chunk */
    unsigned reads;                 /* read() calls (back-pressure tests: the client must stop reading) */
    bool fired[FS_MAX_EVENTS];
    uint8_t in[FS_IN_CAP];
    size_t in_len, in_pos;
    uint8_t out[FS_OUT_CAP];
    size_t out_len, parsed;
    bool connected, handshake_done, dropped, eof_after_drain;
    int connects, closes;
    char host[128];
    uint16_t port;
    bool tls;
    char request[4096]; /* the upgrade request as received */
    size_t audio_bytes;
    uint8_t audio[FS_IN_CAP]; /* first FS_IN_CAP bytes of received audio */
    char texts[FS_TEXT_CAP];  /* received text messages, '\n'-separated */
    size_t frames;
    bool mask_ok;
    int client_close_code;
} fake_ws_server_t;

void fs_init(fake_ws_server_t *s, uint32_t *now);
cph_stream_t fs_stream(fake_ws_server_t *s);
/* Appends bytes to the server->client queue. */
void fs_push(fake_ws_server_t *s, const uint8_t *b, size_t n);
/* Builds an unmasked server frame into out (cap >= len + 10); returns its length. */
size_t fs_frame(uint8_t *out, uint8_t first_byte, const uint8_t *payload, size_t len);
/* Convenience: a final text frame with a NUL-terminated JSON payload. */
size_t fs_text(uint8_t *out, const char *json);

/* Deterministic RNG for tests. */
cph_rng_t test_rng(uint32_t *state);

#endif
