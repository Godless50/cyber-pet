#include <string.h>

#include "cph_internal.h"
#include "cph_utf8.h"
#include "cph_ws.h"

/* ---- SHA-1 (FIPS 180-4) ---- */

static uint32_t rol(uint32_t v, unsigned n)
{
    return (v << n) | (v >> (32u - n));
}

static void sha1_block(uint32_t h[5], const uint8_t *b)
{
    uint32_t w[80], a, bb, c, d, e, t;
    unsigned i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[4 * i] << 24) | ((uint32_t)b[4 * i + 1] << 16) | ((uint32_t)b[4 * i + 2] << 8) |
               (uint32_t)b[4 * i + 3];
    }
    for (i = 16; i < 80; i++) {
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    a = h[0];
    bb = h[1];
    c = h[2];
    d = h[3];
    e = h[4];
    for (i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (bb & c) | (~bb & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = bb ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (bb & c) | (bb & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = bb ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        t = rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol(bb, 30);
        bb = a;
        a = t;
    }
    h[0] += a;
    h[1] += bb;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

void cph_sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint8_t blk[64];
    size_t i, rem;
    uint64_t bits = (uint64_t)len * 8u;
    for (i = 0; i + 64 <= len; i += 64) {
        sha1_block(h, data + i);
    }
    rem = len - i;
    memset(blk, 0, sizeof(blk));
    if (rem > 0) {
        memcpy(blk, data + i, rem);
    }
    blk[rem] = 0x80;
    if (rem >= 56) {
        sha1_block(h, blk);
        memset(blk, 0, sizeof(blk));
    }
    for (i = 0; i < 8; i++) {
        blk[63 - i] = (uint8_t)(bits >> (8 * i));
    }
    sha1_block(h, blk);
    for (i = 0; i < 5; i++) {
        out[4 * i] = (uint8_t)(h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(h[i] >> 8);
        out[4 * i + 3] = (uint8_t)h[i];
    }
}

size_t cph_base64_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 4 * ((len + 2) / 3), i, o = 0;
    if (n + 1 > cap) {
        return 0;
    }
    for (i = 0; i + 2 < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = tbl[(v >> 18) & 63u];
        out[o++] = tbl[(v >> 12) & 63u];
        out[o++] = tbl[(v >> 6) & 63u];
        out[o++] = tbl[v & 63u];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        out[o++] = tbl[(v >> 18) & 63u];
        out[o++] = tbl[(v >> 12) & 63u];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63u] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

void cph_ws_accept_for_key(const char *key, char out[29])
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t buf[128], dig[20];
    size_t kl = strlen(key);
    if (kl > sizeof(buf) - sizeof(guid)) {
        kl = sizeof(buf) - sizeof(guid);
    }
    memcpy(buf, key, kl);
    memcpy(buf + kl, guid, sizeof(guid) - 1);
    cph_sha1(buf, kl + sizeof(guid) - 1, dig);
    (void)cph_base64_encode(dig, 20, out, 29);
}

/* ---- parser ---- */

void cph_ws_parser_init(cph_ws_parser_t *p, uint8_t *msg_buf, size_t msg_cap)
{
    memset(p, 0, sizeof(*p));
    p->msg = msg_buf;
    p->msg_cap = msg_cap;
    p->close_code = 1005;
}

void cph_ws_parser_set_sink(cph_ws_parser_t *p, void (*on_data)(void *user, const uint8_t *data, size_t len),
                            void *user, uint64_t max_message)
{
    p->on_data = on_data;
    p->data_user = user;
    p->stream_cap = max_message;
}

/* Incremental UTF-8 validation of a streamed TEXT message (same rules as cph_utf8_valid, U+0000 allowed
 * as in RFC 6455). false on the first invalid byte. */
static bool u8_step(cph_ws_parser_t *p, const uint8_t *d, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (p->u8_need > 0) {
            if (c < p->u8_lo || c > p->u8_hi) {
                return false;
            }
            p->u8_need--;
            p->u8_lo = 0x80u;
            p->u8_hi = 0xBFu;
            continue;
        }
        p->u8_lo = 0x80u;
        p->u8_hi = 0xBFu;
        if (c < 0x80u) {
            continue;
        }
        if (c >= 0xC2u && c <= 0xDFu) {
            p->u8_need = 1;
        } else if (c >= 0xE0u && c <= 0xEFu) {
            p->u8_need = 2;
            if (c == 0xE0u) {
                p->u8_lo = 0xA0u;
            } else if (c == 0xEDu) {
                p->u8_hi = 0x9Fu;
            }
        } else if (c >= 0xF0u && c <= 0xF4u) {
            p->u8_need = 3;
            if (c == 0xF0u) {
                p->u8_lo = 0x90u;
            } else if (c == 0xF4u) {
                p->u8_hi = 0x8Fu;
            }
        } else {
            return false;
        }
    }
    return true;
}

static size_t header_need(const uint8_t *h, size_t have)
{
    size_t need = 2;
    if (have < 2) {
        return 2;
    }
    if ((h[1] & 0x7Fu) == 126u) {
        need += 2;
    } else if ((h[1] & 0x7Fu) == 127u) {
        need += 8;
    }
    if ((h[1] & 0x80u) != 0) {
        need += 4;
    }
    return need;
}

/* UTF-8 check that allows U+0000 (valid in WebSocket text). */
static bool ws_utf8_ok(const uint8_t *s, size_t len)
{
    size_t start = 0, i;
    for (i = 0; i <= len; i++) {
        if (i == len || s[i] == 0) {
            if (!cph_utf8_valid((const char *)s + start, i - start, NULL)) {
                return false;
            }
            start = i + 1;
        }
    }
    return true;
}

static bool close_code_ok(uint16_t c)
{
    return (c >= 1000 && c <= 1003) || (c >= 1007 && c <= 1011) || (c >= 3000 && c <= 4999);
}

static cph_wsp_event_t fail(cph_ws_parser_t *p, uint16_t code)
{
    p->error_code = code;
    return CPH_WSP_ERROR;
}

/* Validates a complete header; returns NEED_MORE to continue, ERROR otherwise. */
static cph_wsp_event_t header_done(cph_ws_parser_t *p)
{
    const uint8_t *h = p->hdr;
    uint8_t l7 = h[1] & 0x7Fu;
    uint64_t len = l7;
    size_t i;
    p->fin = (h[0] & 0x80u) != 0;
    p->opcode = h[0] & 0x0Fu;
    if ((h[0] & 0x70u) != 0 || (h[1] & 0x80u) != 0) {
        return fail(p, 1002); /* RSV bits without extension / masked server frame */
    }
    if (l7 == 126u) {
        len = ((uint64_t)h[2] << 8) | h[3];
        if (len < 126u) {
            return fail(p, 1002);
        }
    } else if (l7 == 127u) {
        len = 0;
        for (i = 0; i < 8; i++) {
            len = (len << 8) | h[2 + i];
        }
        if ((h[2] & 0x80u) != 0 || len <= 0xFFFFu) {
            return fail(p, 1002);
        }
    }
    p->payload_len = len;
    p->payload_got = 0;
    if (p->opcode >= 8u) {
        if (p->opcode > CPH_WS_OP_PONG || !p->fin || len > 125u) {
            return fail(p, 1002);
        }
        p->ctl_len = 0;
    } else {
        if (p->opcode > CPH_WS_OP_BINARY) {
            return fail(p, 1002);
        }
        if (p->opcode == CPH_WS_OP_CONT) {
            if (!p->in_message) {
                return fail(p, 1002);
            }
        } else {
            if (p->in_message) {
                return fail(p, 1002);
            }
            p->in_message = true;
            p->msg_opcode = p->opcode;
            p->msg_len = 0;
            p->stream_len = 0;
            p->u8_need = 0;
        }
        if (p->on_data != NULL) {
            if (len > p->stream_cap - p->stream_len) {
                return fail(p, 1009);
            }
        } else if (len > (uint64_t)(p->msg_cap - p->msg_len)) {
            return fail(p, 1009);
        }
    }
    return CPH_WSP_NEED_MORE;
}

static cph_wsp_event_t frame_done(cph_ws_parser_t *p)
{
    p->hdr_len = 0;
    switch (p->opcode) {
    case CPH_WS_OP_PING: return CPH_WSP_PING;
    case CPH_WS_OP_PONG: return CPH_WSP_PONG;
    case CPH_WS_OP_CLOSE:
        if (p->ctl_len == 1) {
            return fail(p, 1002);
        }
        p->close_code = 1005;
        if (p->ctl_len >= 2) {
            p->close_code = (uint16_t)((p->ctl[0] << 8) | p->ctl[1]);
            if (!close_code_ok(p->close_code)) {
                return fail(p, 1002);
            }
            if (!ws_utf8_ok(p->ctl + 2, p->ctl_len - 2)) {
                return fail(p, 1007);
            }
        }
        return CPH_WSP_CLOSE;
    default: break;
    }
    if (!p->fin) {
        return CPH_WSP_NEED_MORE;
    }
    p->in_message = false;
    if (p->msg_opcode == CPH_WS_OP_TEXT) {
        if (p->on_data != NULL ? p->u8_need != 0 : !ws_utf8_ok(p->msg, p->msg_len)) {
            return fail(p, 1007);
        }
        return CPH_WSP_TEXT;
    }
    return CPH_WSP_BINARY;
}

cph_wsp_event_t cph_ws_parser_feed(cph_ws_parser_t *p, const uint8_t *data, size_t len, size_t *consumed)
{
    size_t i = 0;
    *consumed = 0;
    if (p->error_code != 0) {
        return CPH_WSP_ERROR;
    }
    while (i < len) {
        size_t need = header_need(p->hdr, p->hdr_len);
        if (p->hdr_len < need) {
            p->hdr[p->hdr_len++] = data[i++];
            need = header_need(p->hdr, p->hdr_len);
            if (p->hdr_len == need) {
                cph_wsp_event_t e = header_done(p);
                if (e == CPH_WSP_ERROR) {
                    *consumed = i;
                    return e;
                }
                if (p->payload_len == 0) {
                    e = frame_done(p);
                    if (e != CPH_WSP_NEED_MORE) {
                        *consumed = i;
                        return e;
                    }
                }
            }
            continue;
        }
        {
            uint64_t left = p->payload_len - p->payload_got;
            size_t n = (size_t)((uint64_t)(len - i) < left ? (uint64_t)(len - i) : left);
            if (p->opcode >= 8u) {
                memcpy(p->ctl + p->ctl_len, data + i, n);
                p->ctl_len += n;
            } else if (p->on_data != NULL) {
                if (p->msg_opcode == CPH_WS_OP_TEXT && !u8_step(p, data + i, n)) {
                    *consumed = i;
                    return fail(p, 1007);
                }
                p->on_data(p->data_user, data + i, n);
                p->stream_len += n;
                p->msg_len = (size_t)p->stream_len;
            } else {
                memcpy(p->msg + p->msg_len, data + i, n);
                p->msg_len += n;
            }
            p->payload_got += n;
            i += n;
            if (p->payload_got == p->payload_len) {
                cph_wsp_event_t e = frame_done(p);
                if (e != CPH_WSP_NEED_MORE) {
                    *consumed = i;
                    return e;
                }
            }
        }
    }
    *consumed = i;
    return CPH_WSP_NEED_MORE;
}

size_t cph_ws_frame_header(uint8_t out[14], uint8_t opcode, bool fin, uint64_t len, const uint8_t mask[4])
{
    size_t n = 2, i;
    out[0] = (uint8_t)((fin ? 0x80u : 0u) | (opcode & 0x0Fu));
    if (len < 126u) {
        out[1] = (uint8_t)(0x80u | len);
    } else if (len <= 0xFFFFu) {
        out[1] = 0x80u | 126u;
        out[2] = (uint8_t)(len >> 8);
        out[3] = (uint8_t)len;
        n = 4;
    } else {
        out[1] = 0x80u | 127u;
        for (i = 0; i < 8; i++) {
            out[2 + i] = (uint8_t)(len >> (56 - 8 * i));
        }
        n = 10;
    }
    memcpy(out + n, mask, 4);
    return n + 4;
}

/* ---- client ---- */

const char *cph_ws_err_name(cph_ws_err_t e)
{
    switch (e) {
    case CPH_WS_OK: return "ok";
    case CPH_WS_TIMEOUT: return "timeout";
    case CPH_WS_CLOSED: return "closed";
    case CPH_WS_HANDSHAKE: return "handshake";
    case CPH_WS_PROTOCOL: return "protocol";
    case CPH_WS_IO: return "io";
    case CPH_WS_CONNECT: return "connect";
    case CPH_WS_TLS: return "tls";
    case CPH_WS_BAD_ARG: return "bad_arg";
    }
    return "unknown";
}

static uint32_t ws_now(const cph_ws_t *ws)
{
    return ws->clock.now_ms(ws->clock.ctx);
}

static uint32_t left_ms(const cph_ws_t *ws, uint32_t deadline)
{
    int32_t d = (int32_t)(deadline - ws_now(ws));
    return d > 0 ? (uint32_t)d : 0u;
}

void cph_ws_set_stream_sink(cph_ws_t *ws, void (*on_data)(void *user, const uint8_t *data, size_t len), void *user,
                            uint64_t max_message)
{
    cph_ws_parser_set_sink(&ws->parser, on_data, user, max_message);
}

void cph_ws_set_read_gate(cph_ws_t *ws, bool (*gate)(void *user), void *user)
{
    ws->read_gate = gate;
    ws->gate_user = user;
}

void cph_ws_abort(cph_ws_t *ws)
{
    if (ws->state != CPH_WSS_IDLE && ws->state != CPH_WSS_CLOSED) {
        ws->stream.close(ws->stream.ctx);
    }
    ws->state = CPH_WSS_CLOSED;
}

/* Writes everything before the deadline. TIMEOUT only if NOTHING was written (the caller may try again,
 * the connection is intact); a frame that was partly written and cannot be completed returns IO. */
static cph_ws_err_t write_all(cph_ws_t *ws, const uint8_t *d, size_t len, uint32_t deadline)
{
    size_t total = len;
    while (len > 0) {
        size_t w = 0;
        cph_stream_err_t e = ws->stream.write(ws->stream.ctx, d, len, &w, left_ms(ws, deadline));
        if (e == CPH_ST_OK && w > 0 && w <= len) {
            d += w;
            len -= w;
            continue;
        }
        if (e == CPH_ST_TIMEOUT && left_ms(ws, deadline) > 0) {
            continue;
        }
        /* review 3 #8: once a write call has been made for this frame, the byte stream (a TLS layer in
         * particular) may hold part of a record although it reported "nothing written"; a later retry
         * with another frame / mask would corrupt the stream. A timeout therefore makes the connection
         * unusable: it is dropped and the error is IO, never a retryable "busy". */
        (void)total;
        cph_ws_abort(ws);
        return CPH_WS_IO;
    }
    return CPH_WS_OK;
}

static cph_ws_err_t send_frame(cph_ws_t *ws, uint8_t opcode, const uint8_t *data, size_t len, uint32_t deadline)
{
    uint8_t hdr[14], mask[4];
    size_t hl, off = 0;
    cph_ws_err_t e;
    ws->rng.fill(ws->rng.ctx, mask, 4);
    hl = cph_ws_frame_header(hdr, opcode, true, len, mask);
    ws->tx_partial = 0;
    e = write_all(ws, hdr, hl, deadline);
    if (e == CPH_WS_TIMEOUT) {
        return e; /* busy: nothing of this frame left the client */
    }
    ws->tx_partial = 1;
    while (e == CPH_WS_OK && off < len) {
        size_t n = len - off < sizeof(ws->tx) ? len - off : sizeof(ws->tx), i;
        for (i = 0; i < n; i++) {
            ws->tx[i] = (uint8_t)(data[off + i] ^ mask[(off + i) & 3u]);
        }
        e = write_all(ws, ws->tx, n, deadline);
        off += n;
    }
    ws->tx_partial = 0;
    if (e != CPH_WS_OK) {
        cph_ws_abort(ws);
        e = CPH_WS_IO;
    }
    return e;
}

static bool hdr_value_ok(const char *v)
{
    for (; *v != '\0'; v++) {
        if (*v == '\r' || *v == '\n') {
            return false;
        }
    }
    return true;
}

/* Case-insensitive token search in a comma-separated header value. */
static bool has_token(const char *v, size_t vl, const char *tok)
{
    size_t tl = strlen(tok), i = 0;
    while (i < vl) {
        size_t s, e;
        while (i < vl && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) {
            i++;
        }
        s = i;
        while (i < vl && v[i] != ',') {
            i++;
        }
        e = i;
        while (e > s && (v[e - 1] == ' ' || v[e - 1] == '\t')) {
            e--;
        }
        if (e - s == tl && cph_ascii_ieq_n(v + s, tl, tok)) {
            return true;
        }
    }
    return false;
}

static cph_ws_err_t map_stream(cph_stream_err_t e)
{
    switch (e) {
    case CPH_ST_OK: return CPH_WS_OK;
    case CPH_ST_TIMEOUT: return CPH_WS_TIMEOUT;
    case CPH_ST_CONNECT: return CPH_WS_CONNECT;
    case CPH_ST_TLS: return CPH_WS_TLS;
    case CPH_ST_BAD_ARG: return CPH_WS_BAD_ARG;
    case CPH_ST_CLOSED:
    case CPH_ST_IO: break;
    }
    return CPH_WS_IO;
}

static cph_ws_err_t parse_response(cph_ws_t *ws, size_t hlen, const char *accept)
{
    char *p = ws->hs, *end = ws->hs + hlen;
    char *eol = strstr(p, "\r\n");
    bool up = false, conn = false, acc = false;
    if (eol == NULL || strncmp(p, "HTTP/1.", 7) != 0 || eol - p < 12 || p[8] != ' ') {
        return CPH_WS_HANDSHAKE;
    }
    ws->http_status = (p[9] - '0') * 100 + (p[10] - '0') * 10 + (p[11] - '0');
    if (ws->http_status != 101) {
        return CPH_WS_HANDSHAKE;
    }
    p = eol + 2;
    while (p < end && !(p[0] == '\r' && p[1] == '\n')) {
        char *colon, *v, *ve;
        eol = strstr(p, "\r\n");
        if (eol == NULL) {
            return CPH_WS_HANDSHAKE;
        }
        colon = memchr(p, ':', (size_t)(eol - p));
        if (colon == NULL) {
            return CPH_WS_HANDSHAKE;
        }
        v = colon + 1;
        while (v < eol && (*v == ' ' || *v == '\t')) {
            v++;
        }
        ve = eol;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) {
            ve--;
        }
        if (cph_ascii_ieq_n(p, (size_t)(colon - p), "upgrade")) {
            up = cph_ascii_ieq_n(v, (size_t)(ve - v), "websocket");
        } else if (cph_ascii_ieq_n(p, (size_t)(colon - p), "connection")) {
            conn = has_token(v, (size_t)(ve - v), "upgrade");
        } else if (cph_ascii_ieq_n(p, (size_t)(colon - p), "sec-websocket-accept")) {
            acc = (size_t)(ve - v) == strlen(accept) && memcmp(v, accept, strlen(accept)) == 0;
        } else if (cph_ascii_ieq_n(p, (size_t)(colon - p), "sec-websocket-extensions") ||
                   cph_ascii_ieq_n(p, (size_t)(colon - p), "sec-websocket-protocol")) {
            return CPH_WS_HANDSHAKE; /* nothing was offered */
        }
        p = eol + 2;
    }
    return (up && conn && acc) ? CPH_WS_OK : CPH_WS_HANDSHAKE;
}

cph_ws_err_t cph_ws_connect(cph_ws_t *ws, cph_stream_t stream, cph_rng_t rng, cph_clock_t clock, const char *host,
                            uint16_t port, bool tls, const char *path_query, const cph_header_t *extra_headers,
                            size_t extra_count, size_t max_message, uint32_t timeout_ms)
{
    uint8_t keyraw[16];
    char key[32], accept[29];
    cph_sbuf_t b;
    size_t i, hlen = 0, req_len;
    uint32_t t0, deadline;
    cph_stream_err_t se;
    cph_ws_err_t e;
    char *term;
    if (ws == NULL || stream.connect == NULL || stream.read == NULL || stream.write == NULL || stream.close == NULL ||
        rng.fill == NULL || clock.now_ms == NULL || host == NULL || host[0] == '\0' || path_query == NULL ||
        path_query[0] != '/' || !hdr_value_ok(host) || !hdr_value_ok(path_query) || strchr(path_query, ' ') != NULL ||
        (extra_count > 0 && extra_headers == NULL)) {
        return CPH_WS_BAD_ARG;
    }
    for (i = 0; i < extra_count; i++) {
        if (extra_headers[i].name == NULL || extra_headers[i].value == NULL || !hdr_value_ok(extra_headers[i].name) ||
            !hdr_value_ok(extra_headers[i].value) || strchr(extra_headers[i].name, ':') != NULL) {
            return CPH_WS_BAD_ARG;
        }
    }
    memset(ws, 0, sizeof(*ws));
    ws->stream = stream;
    ws->rng = rng;
    ws->clock = clock;
    ws->max_message = (max_message == 0 || max_message > CPH_WS_MAX_MESSAGE_BYTES) ? CPH_WS_MAX_MESSAGE_BYTES : max_message;
    cph_ws_parser_init(&ws->parser, ws->msg, ws->max_message);
    t0 = ws_now(ws);
    deadline = t0 + timeout_ms;

    rng.fill(rng.ctx, keyraw, sizeof(keyraw));
    (void)cph_base64_encode(keyraw, sizeof(keyraw), key, sizeof(key));
    cph_ws_accept_for_key(key, accept);
    cph_sbuf_init(&b, ws->hs, sizeof(ws->hs));
    cph_sbuf_put(&b, "GET ");
    cph_sbuf_put(&b, path_query);
    cph_sbuf_put(&b, " HTTP/1.1\r\nHost: ");
    cph_sbuf_put(&b, host);
    if (port != (tls ? 443u : 80u)) {
        cph_sbuf_putc(&b, ':');
        cph_sbuf_put_uint(&b, port);
    }
    cph_sbuf_put(&b, "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ");
    cph_sbuf_put(&b, key);
    cph_sbuf_put(&b, "\r\nSec-WebSocket-Version: 13\r\n");
    for (i = 0; i < extra_count; i++) {
        cph_sbuf_put(&b, extra_headers[i].name);
        cph_sbuf_put(&b, ": ");
        cph_sbuf_put(&b, extra_headers[i].value);
        cph_sbuf_put(&b, "\r\n");
    }
    cph_sbuf_put(&b, "\r\n");
    req_len = cph_sbuf_finish(&b);
    if (req_len == 0) {
        cph_secure_zero(ws->hs, sizeof(ws->hs)); /* may hold part of the auth header */
        return CPH_WS_BAD_ARG;
    }
    se = stream.connect(stream.ctx, host, port, tls, timeout_ms);
    if (se != CPH_ST_OK) {
        cph_secure_zero(ws->hs, sizeof(ws->hs));
        ws->state = CPH_WSS_CLOSED;
        return se == CPH_ST_TIMEOUT ? CPH_WS_TIMEOUT : map_stream(se);
    }
    ws->state = CPH_WSS_CLOSING; /* stream open, not yet upgraded (abort closes it) */
    e = write_all(ws, (const uint8_t *)ws->hs, req_len, deadline);
    cph_secure_zero(ws->hs, sizeof(ws->hs));
    if (e != CPH_WS_OK) {
        cph_ws_abort(ws);
        return e;
    }
    for (;;) {
        size_t got = 0;
        uint32_t lm = left_ms(ws, deadline);
        if (hlen >= sizeof(ws->hs) - 1) {
            cph_ws_abort(ws);
            return CPH_WS_HANDSHAKE; /* response header too large */
        }
        if (lm == 0) {
            cph_ws_abort(ws);
            return CPH_WS_TIMEOUT;
        }
        se = stream.read(stream.ctx, (uint8_t *)ws->hs + hlen, sizeof(ws->hs) - 1 - hlen, &got, lm);
        if (se == CPH_ST_TIMEOUT) {
            continue;
        }
        if (se != CPH_ST_OK || got == 0) {
            cph_ws_abort(ws);
            return CPH_WS_IO;
        }
        hlen += got;
        ws->hs[hlen] = '\0';
        if (memchr(ws->hs, '\0', hlen) != NULL) {
            cph_ws_abort(ws);
            return CPH_WS_HANDSHAKE;
        }
        term = strstr(ws->hs, "\r\n\r\n");
        if (term != NULL) {
            size_t head = (size_t)(term - ws->hs) + 4;
            size_t extra = hlen - head;
            e = parse_response(ws, head, accept);
            if (e != CPH_WS_OK) {
                cph_ws_abort(ws);
                return e;
            }
            if (extra > sizeof(ws->rx)) {
                cph_ws_abort(ws);
                return CPH_WS_PROTOCOL;
            }
            memcpy(ws->rx, ws->hs + head, extra);
            ws->rx_len = extra;
            ws->rx_pos = 0;
            break;
        }
    }
    ws->state = CPH_WSS_OPEN;
    ws->handshake_ms = ws_now(ws) - t0;
    return CPH_WS_OK;
}

cph_ws_err_t cph_ws_send(cph_ws_t *ws, uint8_t opcode, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (ws == NULL || (opcode != CPH_WS_OP_TEXT && opcode != CPH_WS_OP_BINARY) || (data == NULL && len > 0)) {
        return CPH_WS_BAD_ARG;
    }
    if (ws->state != CPH_WSS_OPEN) {
        return CPH_WS_CLOSED;
    }
    return send_frame(ws, opcode, data, len, ws_now(ws) + timeout_ms);
}

static cph_ws_err_t send_close(cph_ws_t *ws, uint16_t code, uint32_t deadline)
{
    uint8_t pl[2];
    cph_ws_err_t e;
    if (ws->close_sent) {
        return CPH_WS_OK;
    }
    pl[0] = (uint8_t)(code >> 8);
    pl[1] = (uint8_t)code;
    ws->close_sent = true;
    e = send_frame(ws, CPH_WS_OP_CLOSE, pl, 2, deadline);
    return e;
}

/* Core receive loop; returns OK with a data message, or the terminal / timeout condition. */
/* Control frames answered per recv call before it gives up with TIMEOUT (a ping / pong flood must not keep
 * the caller inside forever; the deadline is also checked on every iteration). */
#define CPH_WS_MAX_CONTROL_PER_CALL 64u
#define CPH_WS_DRAIN_READS 64u
#define CPH_WS_DRAIN_MS 2u

static cph_ws_err_t recv_until(cph_ws_t *ws, cph_ws_message_t *m, uint32_t deadline)
{
    unsigned controls = 0, drained = 0;
    bool first_read = true;
    for (;;) {
        if (controls >= CPH_WS_MAX_CONTROL_PER_CALL) {
            return CPH_WS_TIMEOUT;
        }
        if (ws->rx_pos < ws->rx_len) {
            size_t c = 0;
            cph_wsp_event_t ev = cph_ws_parser_feed(&ws->parser, ws->rx + ws->rx_pos, ws->rx_len - ws->rx_pos, &c);
            ws->rx_pos += c;
            switch (ev) {
            case CPH_WSP_TEXT:
            case CPH_WSP_BINARY:
                m->type = ev == CPH_WSP_TEXT ? CPH_WS_OP_TEXT : CPH_WS_OP_BINARY;
                m->data = ws->parser.on_data != NULL ? NULL : ws->parser.msg;
                m->len = ws->parser.on_data != NULL ? (size_t)ws->parser.stream_len : ws->parser.msg_len;
                return CPH_WS_OK;
            case CPH_WSP_PING:
                controls++;
                if (ws->state == CPH_WSS_OPEN &&
                    send_frame(ws, CPH_WS_OP_PONG, ws->parser.ctl, ws->parser.ctl_len, ws_now(ws) + 1000u) != CPH_WS_OK) {
                    return CPH_WS_IO;
                }
                continue;
            case CPH_WSP_PONG:
                controls++;
                continue;
            case CPH_WSP_CLOSE:
                ws->close_code = ws->parser.close_code;
                if (!ws->close_sent && ws->state == CPH_WSS_OPEN) {
                    uint16_t echo = ws->close_code == 1005 ? 1000 : ws->close_code;
                    (void)send_close(ws, echo, ws_now(ws) + 1000u);
                }
                cph_ws_abort(ws);
                return CPH_WS_CLOSED;
            case CPH_WSP_ERROR:
                (void)send_close(ws, ws->parser.error_code, ws_now(ws) + 500u);
                ws->close_code = ws->parser.error_code;
                cph_ws_abort(ws);
                return CPH_WS_PROTOCOL;
            case CPH_WSP_NEED_MORE: break;
            }
        }
        if (ws->state == CPH_WSS_CLOSED) {
            return CPH_WS_CLOSED;
        }
        if (!first_read && left_ms(ws, deadline) == 0) {
            /* deadline checked on every iteration, not only after an idle read. Bytes that are already
             * waiting are still taken (a poll with timeout 0 drains what has arrived), but only while the
             * clock has not moved past the deadline by more than CPH_WS_DRAIN_MS and for at most
             * CPH_WS_DRAIN_READS reads: a trickling or flooding peer cannot extend the call */
            if (drained >= CPH_WS_DRAIN_READS || (int32_t)(ws_now(ws) - deadline) > (int32_t)CPH_WS_DRAIN_MS) {
                return CPH_WS_TIMEOUT;
            }
            drained++;
        }
        first_read = false;
        if (ws->read_gate != NULL && !ws->read_gate(ws->gate_user)) {
            return CPH_WS_TIMEOUT; /* the consumer is full: leave the bytes in the socket */
        }
        {
            size_t got = 0;
            cph_stream_err_t se = ws->stream.read(ws->stream.ctx, ws->rx, sizeof(ws->rx), &got, left_ms(ws, deadline));
            if (se == CPH_ST_TIMEOUT || (se == CPH_ST_OK && got == 0)) {
                if (left_ms(ws, deadline) == 0) {
                    return CPH_WS_TIMEOUT;
                }
                continue;
            }
            if (se != CPH_ST_OK || got > sizeof(ws->rx)) {
                ws->close_code = 1006;
                cph_ws_abort(ws);
                return CPH_WS_IO;
            }
            ws->rx_pos = 0;
            ws->rx_len = got;
        }
    }
}

cph_ws_err_t cph_ws_recv(cph_ws_t *ws, cph_ws_message_t *m, uint32_t timeout_ms)
{
    if (ws == NULL || m == NULL) {
        return CPH_WS_BAD_ARG;
    }
    memset(m, 0, sizeof(*m));
    if (ws->state != CPH_WSS_OPEN) {
        return CPH_WS_CLOSED;
    }
    return recv_until(ws, m, ws_now(ws) + timeout_ms);
}

cph_ws_err_t cph_ws_close(cph_ws_t *ws, uint16_t code, uint32_t timeout_ms)
{
    uint32_t deadline;
    cph_ws_err_t e;
    if (ws == NULL) {
        return CPH_WS_BAD_ARG;
    }
    if (ws->state != CPH_WSS_OPEN) {
        cph_ws_abort(ws);
        return CPH_WS_OK;
    }
    deadline = ws_now(ws) + timeout_ms;
    e = send_close(ws, code, deadline);
    if (e != CPH_WS_OK) {
        return e;
    }
    for (;;) {
        cph_ws_message_t m;
        e = recv_until(ws, &m, deadline);
        if (e == CPH_WS_OK) {
            continue; /* data after our close is discarded */
        }
        cph_ws_abort(ws);
        return e == CPH_WS_CLOSED ? CPH_WS_OK : e;
    }
}
