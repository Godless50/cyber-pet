#include <string.h>

#include "cph_http1.h"
#include "cph_internal.h"

void cph_http1_cfg_defaults(cph_http1_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->slice_ms = 100;
    cfg->connect_timeout_ms = 8000;
    cfg->keep_alive = true;
    cfg->max_idle_ms = 4000;
    cfg->user_agent = "cyberpet-harness/1";
}

static bool ua_ok(const char *s)
{
    size_t n = 0;
    if (s == NULL) {
        return false;
    }
    for (; *s != '\0'; s++, n++) {
        if ((unsigned char)*s < 0x20u || (unsigned char)*s == 0x7Fu) {
            return false;
        }
    }
    return n > 0 && n < 128;
}

cph_status_t cph_http1_init(cph_http1_t *c, const cph_http1_cfg_t *cfg, cph_stream_t stream, cph_clock_t clock)
{
    if (c == NULL || stream.connect == NULL || stream.read == NULL || stream.write == NULL || stream.close == NULL ||
        clock.now_ms == NULL) {
        return CPH_ERR_ARG;
    }
    if (cfg != NULL && cfg->magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    memset(c, 0, sizeof(*c));
    if (cfg != NULL) {
        c->cfg = *cfg;
    } else {
        cph_http1_cfg_defaults(&c->cfg);
    }
    if (c->cfg.slice_ms < 50 || c->cfg.slice_ms > 2000 || c->cfg.connect_timeout_ms < 500 ||
        c->cfg.connect_timeout_ms > 60000 || c->cfg.max_idle_ms > 600000 || !ua_ok(c->cfg.user_agent)) {
        return CPH_ERR_CONFIG;
    }
    c->stream = stream;
    c->clock = clock;
    return CPH_OK;
}

void cph_http1_close(cph_http1_t *c)
{
    if (c == NULL) {
        return;
    }
    if (c->connected) {
        c->stream.close(c->stream.ctx);
    }
    c->connected = false;
    c->rx_pos = c->rx_len = 0;
    c->requests_on_conn = 0;
}

/* ---- URL / header validation ---- */

bool cph_http1_parse_url(const char *url, bool *tls, char *host, size_t host_cap, uint16_t *port, const char **path)
{
    const char *p, *h;
    size_t hl;
    unsigned long pv = 0;
    if (url == NULL) {
        return false;
    }
    if (strncmp(url, "https://", 8) == 0) {
        *tls = true;
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *tls = false;
        p = url + 7;
    } else {
        return false;
    }
    h = p;
    while (*p != '\0' && *p != '/' && *p != '?' && *p != ':' && *p != '#') {
        unsigned char ch = (unsigned char)*p;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' ||
              ch == '.' || ch == '_')) {
            return false; /* no userinfo, no IPv6 literals, no spaces / controls */
        }
        p++;
    }
    hl = (size_t)(p - h);
    if (hl == 0 || hl >= host_cap) {
        return false;
    }
    memcpy(host, h, hl);
    host[hl] = '\0';
    *port = *tls ? 443u : 80u;
    if (*p == ':') {
        size_t digits = 0;
        p++;
        while (*p >= '0' && *p <= '9') {
            pv = pv * 10u + (unsigned long)(*p - '0');
            if (pv > 65535u) {
                return false;
            }
            p++;
            digits++;
        }
        if (digits == 0 || pv == 0) {
            return false;
        }
        *port = (uint16_t)pv;
    }
    if (*p == '#') {
        return false;
    }
    if (*p != '\0' && *p != '/' && *p != '?') {
        return false;
    }
    *path = p;
    for (; *p != '\0'; p++) {
        if ((unsigned char)*p <= 0x20u || (unsigned char)*p >= 0x7Fu || *p == '#') {
            return false;
        }
    }
    return true;
}

static bool name_ok(const char *s)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    for (; *s != '\0'; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch <= 0x20u || ch >= 0x7Fu || ch == ':' || ch == '(' || ch == ')' || ch == ',' || ch == ';' ||
            ch == '"' || ch == '/' || ch == '[' || ch == ']' || ch == '=' || ch == '{' || ch == '}' || ch == '\\') {
            return false;
        }
    }
    return true;
}

static bool value_ok(const char *s)
{
    if (s == NULL) {
        return false;
    }
    for (; *s != '\0'; s++) {
        unsigned char ch = (unsigned char)*s;
        if ((ch < 0x20u && ch != '\t') || ch == 0x7Fu) {
            return false;
        }
    }
    return true;
}

static bool ieq(const char *a, const char *b)
{
    return cph_ascii_ieq_n(a, strlen(a), b);
}

/* ---- call state ---- */

typedef struct {
    cph_http1_t *c;
    const cph_http_request_t *req;
    cph_http_response_t *resp;
    uint32_t deadline;
    uint32_t last_rx;  /* time of the last received byte (or of the end of the request) */
    bool got_any;      /* a response byte arrived */
    bool eof;          /* the peer closed the connection */
    uint32_t cb_ms;    /* time spent inside on_chunk (not counted against timeout / stall) */
    uint32_t last_idle;
    size_t head_bytes; /* response head bytes so far */
    /* response head */
    int status;
    bool http11;
    bool conn_close;
    bool chunked;
    bool has_cl;
    bool has_te;
    uint64_t cl;
} call_t;

static uint32_t now_ms(const cph_http1_t *c)
{
    return c->clock.now_ms(c->clock.ctx);
}

static uint32_t left_ms(const call_t *k)
{
    uint32_t now = now_ms(k->c);
    int32_t d = (int32_t)(k->deadline + k->cb_ms - now); /* callback time is not network time */
    if (k->req->abs_deadline_at != 0) {
        int32_t a = (int32_t)(k->req->abs_deadline_at - now); /* ...but the absolute cap counts everything */
        if (a < d) {
            d = a;
        }
    }
    return d > 0 ? (uint32_t)d : 0u;
}

static uint32_t slice_ms(const call_t *k, uint32_t left)
{
    return left < k->c->cfg.slice_ms ? left : k->c->cfg.slice_ms;
}

static cph_transport_err_t map_connect(cph_stream_err_t e)
{
    switch (e) {
    case CPH_ST_OK: return CPH_TR_OK;
    case CPH_ST_TIMEOUT: return CPH_TR_TIMEOUT;
    case CPH_ST_TLS: return CPH_TR_TLS;
    case CPH_ST_BAD_ARG: return CPH_TR_BAD_ARG;
    case CPH_ST_CONNECT:
    case CPH_ST_CLOSED:
    case CPH_ST_IO: break;
    }
    return CPH_TR_CONNECT;
}

static cph_transport_err_t write_all(call_t *k, const uint8_t *d, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t w = 0;
        uint32_t l = left_ms(k);
        cph_stream_err_t e;
        if (l == 0) {
            return CPH_TR_TIMEOUT;
        }
        /* after a TIMEOUT the same (pointer, length) is offered again, as TLS stacks require */
        e = k->c->stream.write(k->c->stream.ctx, d + off, len - off, &w, slice_ms(k, l));
        if (e == CPH_ST_OK && w > 0 && w <= len - off) {
            off += w;
            continue;
        }
        if (e == CPH_ST_TIMEOUT || (e == CPH_ST_OK && w == 0)) {
            continue;
        }
        return CPH_TR_IO;
    }
    return CPH_TR_OK;
}

/* resp->on_idle: after every quiet slice, and at least every CPH_HTTP1_IDLE_MS while bytes keep coming
 * (a TTS socket must be drained even when the LLM stream never pauses). Its time is consumer time. */
#define CPH_HTTP1_IDLE_MS 50u
static void call_idle(call_t *k, bool quiet)
{
    uint32_t t0, spent;
    if (k->resp->on_idle == NULL || k->status < 200 || k->status > 299) {
        return;
    }
    t0 = now_ms(k->c);
    if (!quiet && t0 - k->last_idle < CPH_HTTP1_IDLE_MS) {
        return;
    }
    k->resp->on_idle(k->resp->chunk_user);
    spent = now_ms(k->c) - t0;
    k->cb_ms += spent;
    k->last_rx += spent;
    k->last_idle = now_ms(k->c);
}

/* Makes at least one received byte available in rx. TIMEOUT on deadline / stall, IO on error / EOF
 * (k->eof tells a clean close apart). */
static cph_transport_err_t fill(call_t *k)
{
    cph_http1_t *c = k->c;
    while (c->rx_pos >= c->rx_len) {
        size_t got = 0;
        uint32_t l = left_ms(k), wait, idle;
        cph_stream_err_t e;
        /* the stall clock counts only time spent waiting on the socket: last_rx is moved forward by the time
         * on_chunk took (deliver()); a read is always attempted before a stall or deadline is declared */
        if (l == 0) {
            return CPH_TR_TIMEOUT; /* network deadline (callback time excluded) */
        }
        idle = now_ms(c) - k->last_rx;
        wait = slice_ms(k, l);
        if (k->req->stall_timeout_ms != 0) {
            uint32_t rest = idle < k->req->stall_timeout_ms ? k->req->stall_timeout_ms - idle : 0;
            if (rest < wait) {
                wait = rest;
            }
        }
        call_idle(k, false);
        e = c->stream.read(c->stream.ctx, c->rx, sizeof(c->rx), &got, wait);
        if (e == CPH_ST_OK && got > 0 && got <= sizeof(c->rx)) {
            c->rx_pos = 0;
            c->rx_len = got;
            k->last_rx = now_ms(c);
            k->got_any = true;
            return CPH_TR_OK;
        }
        if (e == CPH_ST_TIMEOUT || (e == CPH_ST_OK && got == 0)) {
            call_idle(k, true);
            if (left_ms(k) == 0) {
                return CPH_TR_TIMEOUT;
            }
            if (k->req->stall_timeout_ms != 0 && now_ms(c) - k->last_rx >= k->req->stall_timeout_ms) {
                return CPH_TR_TIMEOUT;
            }
            continue;
        }
        if (e == CPH_ST_CLOSED) {
            k->eof = true;
        }
        return CPH_TR_IO;
    }
    return CPH_TR_OK;
}

/* Reads one CRLF / LF terminated line into c->head (NUL-terminated, without the line end). Lines longer
 * than the buffer are cut (*cut set) but fully consumed. */
static cph_transport_err_t read_line(call_t *k, size_t *len, bool *cut)
{
    cph_http1_t *c = k->c;
    size_t n = 0;
    *cut = false;
    for (;;) {
        cph_transport_err_t e = fill(k);
        char ch;
        if (e != CPH_TR_OK) {
            return e;
        }
        ch = (char)c->rx[c->rx_pos++];
        if (++k->head_bytes > CPH_HTTP1_MAX_HEADER_BYTES) {
            return CPH_TR_IO;
        }
        if (ch == '\n') {
            if (n > 0 && c->head[n - 1] == '\r') {
                n--;
            }
            c->head[n] = '\0';
            *len = n;
            return CPH_TR_OK;
        }
        if (n < sizeof(c->head) - 1u) {
            c->head[n++] = ch;
        } else {
            *cut = true;
        }
    }
}

static bool has_token(const char *v, const char *tok)
{
    size_t tl = strlen(tok);
    while (*v != '\0') {
        const char *s;
        size_t n;
        while (*v == ' ' || *v == '\t' || *v == ',') {
            v++;
        }
        s = v;
        while (*v != '\0' && *v != ',') {
            v++;
        }
        n = (size_t)(v - s);
        while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) {
            n--;
        }
        if (n == tl && cph_ascii_ieq_n(s, n, tok)) {
            return true;
        }
    }
    return false;
}

static bool parse_u64(const char *s, uint64_t *out)
{
    uint64_t v = 0;
    if (*s < '0' || *s > '9') {
        return false;
    }
    for (; *s >= '0' && *s <= '9'; s++) {
        if (v > (UINT64_MAX - 9u) / 10u) {
            return false;
        }
        v = v * 10u + (uint64_t)(*s - '0');
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    *out = v;
    return *s == '\0';
}

static cph_transport_err_t header_line(call_t *k, char *line)
{
    char *colon = strchr(line, ':');
    char *v;
    size_t vl;
    if (colon == NULL || colon == line || colon[-1] == ' ' || colon[-1] == '\t') {
        return CPH_TR_IO; /* RFC 9112 5.1: no whitespace between the field name and the colon -> reject */
    }
    *colon = '\0';
    v = colon + 1;
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    vl = strlen(v);
    while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) {
        v[--vl] = '\0';
    }
    if (ieq(line, "content-length")) {
        uint64_t n;
        if (!parse_u64(v, &n) || (k->has_cl && n != k->cl)) {
            return CPH_TR_IO; /* malformed / conflicting length: never guess the framing */
        }
        k->has_cl = true;
        k->cl = n;
    } else if (ieq(line, "transfer-encoding")) {
        /* we send no TE / Accept-Encoding: the only acceptable coding is exactly "chunked" (no gzip, no
         * list, no second Transfer-Encoding header) */
        if (k->has_te || !ieq(v, "chunked")) {
            return CPH_TR_IO;
        }
        k->has_te = true;
        k->chunked = true;
    } else if (ieq(line, "connection")) {
        if (has_token(v, "close")) {
            k->conn_close = true;
        }
    } else if (ieq(line, "retry-after")) {
        k->resp->retry_after_ms = cph_parse_retry_after_ms(v, vl);
    }
    return CPH_TR_OK;
}

static cph_transport_err_t read_head(call_t *k)
{
    for (;;) {
        size_t n;
        bool cut;
        cph_transport_err_t e = read_line(k, &n, &cut);
        const char *h = k->c->head;
        int st;
        if (e != CPH_TR_OK) {
            return e;
        }
        if (cut || n < 12 || memcmp(h, "HTTP/1.", 7) != 0 || (h[7] != '0' && h[7] != '1') || h[8] != ' ' ||
            h[9] < '1' || h[9] > '5' || h[10] < '0' || h[10] > '9' || h[11] < '0' || h[11] > '9' ||
            (n > 12 && h[12] != ' ')) {
            return CPH_TR_IO;
        }
        st = (h[9] - '0') * 100 + (h[10] - '0') * 10 + (h[11] - '0');
        k->http11 = h[7] == '1';
        k->status = st;
        k->conn_close = false;
        k->chunked = false;
        k->has_cl = false;
        k->has_te = false;
        k->cl = 0;
        for (;;) {
            e = read_line(k, &n, &cut);
            if (e != CPH_TR_OK) {
                return e;
            }
            if (n == 0) {
                break;
            }
            if (!cut) {
                e = header_line(k, k->c->head);
                if (e != CPH_TR_OK) {
                    return e;
                }
            } else if (cph_ascii_ieq_n(k->c->head, 15, "content-length:") ||
                       cph_ascii_ieq_n(k->c->head, 18, "transfer-encoding:")) {
                return CPH_TR_IO; /* a framing header we could not read completely */
            }
        }
        if (st == 101) {
            return CPH_TR_IO; /* no upgrades on a POST */
        }
        if (st >= 200) {
            return CPH_TR_OK;
        }
        /* 1xx (100 Continue, 103 Early Hints): skip, the final status follows */
    }
}

static cph_transport_err_t deliver(call_t *k, const char *d, size_t n)
{
    cph_http_response_t *r = k->resp;
    if (r->on_chunk != NULL && k->status >= 200 && k->status <= 299) {
        uint32_t t0 = now_ms(k->c), spent;
        bool go = r->on_chunk(r->chunk_user, d, n);
        spent = now_ms(k->c) - t0;
        k->cb_ms += spent;
        k->last_rx += spent; /* the stall clock does not run while the callback works */
        if (!go) {
            return CPH_TR_ABORTED;
        }
        r->body_len += n;
        return CPH_TR_OK;
    }
    {
        size_t room = r->body_cap - 1u - r->body_len, m = n;
        if (m > room) {
            m = room;
            r->truncated = true; /* the rest is read and discarded, so the connection stays usable */
        }
        memcpy(r->body + r->body_len, d, m);
        r->body_len += m;
        r->body[r->body_len] = '\0';
    }
    return CPH_TR_OK;
}

/* Delivers up to max bytes from rx (at least one). */
static cph_transport_err_t take(call_t *k, uint64_t max, uint64_t *taken)
{
    cph_http1_t *c = k->c;
    size_t avail = c->rx_len - c->rx_pos;
    size_t n = (uint64_t)avail < max ? avail : (size_t)max;
    cph_transport_err_t e = deliver(k, (const char *)c->rx + c->rx_pos, n);
    c->rx_pos += n;
    *taken = n;
    return e;
}

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static cph_transport_err_t read_chunked(call_t *k)
{
    for (;;) {
        size_t n, i;
        bool cut;
        uint64_t size = 0, got;
        cph_transport_err_t e = read_line(k, &n, &cut);
        if (e != CPH_TR_OK) {
            return e;
        }
        if (cut || n == 0) {
            return CPH_TR_IO;
        }
        for (i = 0; i < n && k->c->head[i] != ';' && k->c->head[i] != ' ' && k->c->head[i] != '\t'; i++) {
            int hv = hexval(k->c->head[i]);
            if (hv < 0 || size > (UINT64_MAX >> 4)) {
                return CPH_TR_IO;
            }
            size = (size << 4) | (uint64_t)hv;
        }
        if (i == 0) {
            return CPH_TR_IO;
        }
        k->head_bytes = 0; /* the head limit applies per line group, not to the body */
        if (size == 0) {
            /* trailers until the empty line */
            for (;;) {
                e = read_line(k, &n, &cut);
                if (e != CPH_TR_OK) {
                    return e;
                }
                if (n == 0) {
                    return CPH_TR_OK;
                }
            }
        }
        while (size > 0) {
            e = fill(k);
            if (e != CPH_TR_OK) {
                return e;
            }
            e = take(k, size, &got);
            if (e != CPH_TR_OK) {
                return e;
            }
            size -= got;
        }
        e = read_line(k, &n, &cut);
        if (e != CPH_TR_OK) {
            return e;
        }
        if (n != 0) {
            return CPH_TR_IO; /* data longer than the announced chunk size */
        }
    }
}

static cph_transport_err_t read_body(call_t *k, bool *reusable)
{
    uint64_t got;
    cph_transport_err_t e;
    *reusable = false;
    if (k->status == 204 || k->status == 304) {
        *reusable = true;
        return CPH_TR_OK;
    }
    if (k->chunked) {
        e = read_chunked(k);
        /* Content-Length together with Transfer-Encoding: chunked framing wins (RFC 9112 6.3), but the
         * message was ambiguous (smuggling pattern): never reuse that connection */
        *reusable = e == CPH_TR_OK && !k->has_cl;
        return e;
    }
    if (k->has_cl) {
        uint64_t rest = k->cl;
        while (rest > 0) {
            e = fill(k);
            if (e != CPH_TR_OK) {
                return e; /* EOF before Content-Length bytes: incomplete -> IO */
            }
            e = take(k, rest, &got);
            if (e != CPH_TR_OK) {
                return e;
            }
            rest -= got;
        }
        *reusable = true;
        return CPH_TR_OK;
    }
    /* close-delimited */
    for (;;) {
        e = fill(k);
        if (e == CPH_TR_IO && k->eof) {
            return CPH_TR_OK;
        }
        if (e != CPH_TR_OK) {
            return e;
        }
        e = take(k, UINT64_MAX, &got);
        if (e != CPH_TR_OK) {
            return e;
        }
    }
}

static size_t build_head(cph_http1_t *c, const cph_http_request_t *req, const char *path, bool *ok)
{
    cph_sbuf_t b;
    size_t i, n;
    bool has_ua = false;
    for (i = 0; i < req->header_count; i++) {
        if (ieq(req->headers[i].name, "user-agent")) {
            has_ua = true;
        }
    }
    cph_sbuf_init(&b, c->head, sizeof(c->head));
    cph_sbuf_put(&b, "POST ");
    cph_sbuf_put(&b, path[0] == '\0' ? "/" : "");
    if (path[0] == '?') {
        cph_sbuf_putc(&b, '/');
    }
    cph_sbuf_put(&b, path);
    cph_sbuf_put(&b, " HTTP/1.1\r\nHost: ");
    cph_sbuf_put(&b, c->host);
    if (c->port != (c->tls ? 443u : 80u)) {
        cph_sbuf_putc(&b, ':');
        cph_sbuf_put_uint(&b, c->port);
    }
    cph_sbuf_put(&b, "\r\n");
    if (!has_ua) {
        cph_sbuf_put(&b, "User-Agent: ");
        cph_sbuf_put(&b, c->cfg.user_agent);
        cph_sbuf_put(&b, "\r\n");
    }
    cph_sbuf_put(&b, "Content-Length: ");
    cph_sbuf_put_uint(&b, (uint32_t)req->body_len);
    cph_sbuf_put(&b, c->cfg.keep_alive ? "\r\nConnection: keep-alive\r\n" : "\r\nConnection: close\r\n");
    for (i = 0; i < req->header_count; i++) {
        cph_sbuf_put(&b, req->headers[i].name);
        cph_sbuf_put(&b, ": ");
        cph_sbuf_put(&b, req->headers[i].value);
        cph_sbuf_put(&b, "\r\n");
    }
    cph_sbuf_put(&b, "\r\n");
    n = cph_sbuf_finish(&b);
    *ok = n > 0;
    return n;
}

static cph_transport_err_t send_body(call_t *k)
{
    const cph_http_request_t *req = k->req;
    size_t sent = 0;
    if (req->body_read == NULL) {
        return write_all(k, (const uint8_t *)req->body, req->body_len);
    }
    while (sent < req->body_len) {
        size_t want = req->body_len - sent, n;
        cph_transport_err_t e;
        if (want > sizeof(k->c->io)) {
            want = sizeof(k->c->io);
        }
        n = req->body_read(req->body_user, k->c->io, want);
        if (n == 0 || n > want) {
            return CPH_TR_IO;
        }
        e = write_all(k, (const uint8_t *)k->c->io, n);
        if (e != CPH_TR_OK) {
            return e;
        }
        sent += n;
    }
    return CPH_TR_OK;
}

/* One exchange on the (possibly reused) connection. *written: the whole request (head + body) went out -
 * from then on the server may have processed it, so it is never sent again. */
static cph_transport_err_t exchange(call_t *k, const char *path, bool *written, bool *reusable)
{
    cph_http1_t *c = k->c;
    cph_transport_err_t e;
    bool ok;
    size_t hl;
    *written = false;
    *reusable = false;
    hl = build_head(c, k->req, path, &ok);
    if (!ok) {
        cph_secure_zero(c->head, sizeof(c->head));
        return CPH_TR_BAD_ARG;
    }
    e = write_all(k, (const uint8_t *)c->head, hl);
    cph_secure_zero(c->head, sizeof(c->head)); /* the head carries the auth header */
    if (e == CPH_TR_OK) {
        e = send_body(k);
    }
    if (e != CPH_TR_OK) {
        return e;
    }
    *written = true;
    k->last_rx = now_ms(c); /* the stall clock starts when the request is out */
    k->got_any = false;
    k->head_bytes = 0;
    e = read_head(k);
    if (e != CPH_TR_OK) {
        return e;
    }
    k->resp->http_status = k->status;
    e = read_body(k, reusable);
    if (e == CPH_TR_OK && (!k->http11 || k->conn_close || !c->cfg.keep_alive || c->rx_pos < c->rx_len)) {
        *reusable = false; /* bytes after the response = protocol confusion: do not reuse either */
    }
    return e;
}

static void reset_resp(cph_http_response_t *r)
{
    r->http_status = 0;
    r->body_len = 0;
    r->truncated = false;
    r->retry_after_ms = 0;
    r->body[0] = '\0';
}

cph_transport_err_t cph_http1_post(cph_http1_t *c, const cph_http_request_t *req, cph_http_response_t *resp)
{
    char host[CPH_HTTP1_HOST_MAX];
    const char *path = "";
    uint16_t port = 0;
    bool tls = false;
    size_t i;
    int attempt;
    uint32_t t0;
    call_t k;
    cph_transport_err_t e = CPH_TR_BAD_ARG;
    if (resp == NULL) {
        return CPH_TR_BAD_ARG;
    }
    resp->elapsed_ms = 0;
    if (!cph_http_initialised(req, resp) || resp->body == NULL || resp->body_cap == 0) {
        resp->err = CPH_TR_BAD_ARG;
        return resp->err;
    }
    reset_resp(resp);
    if (c == NULL || req == NULL || req->timeout_ms == 0 || req->body_len > 0xFFFFFFFFu ||
        (req->body == NULL && req->body_read == NULL && req->body_len > 0) || (req->header_count > 0 && req->headers == NULL) ||
        !cph_http1_parse_url(req->url, &tls, host, sizeof(host), &port, &path)) {
        resp->err = CPH_TR_BAD_ARG;
        return resp->err;
    }
    for (i = 0; i < req->header_count; i++) {
        const char *n = req->headers[i].name;
        if (!name_ok(n) || !value_ok(req->headers[i].value) || ieq(n, "host") || ieq(n, "content-length") ||
            ieq(n, "transfer-encoding") || ieq(n, "connection")) {
            resp->err = CPH_TR_BAD_ARG;
            return resp->err;
        }
    }
    t0 = now_ms(c);
    memset(&k, 0, sizeof(k));
    k.c = c;
    k.req = req;
    k.resp = resp;
    k.deadline = t0 + req->timeout_ms;
    if (c->connected && (strcmp(c->host, host) != 0 || c->port != port || c->tls != tls)) {
        cph_http1_close(c);
    }
    if (c->connected) {
        /* reuse only a connection that is fresh enough and still quiet: an idle connection that the server
         * closed (EOF / TLS close_notify) or that holds unexpected bytes is replaced BEFORE anything is sent,
         * so a request is never written to a dead socket and then repeated */
        size_t got = 0;
        cph_stream_err_t pe;
        if (now_ms(c) - c->last_used > c->cfg.max_idle_ms) {
            c->idle_expired++;
            cph_http1_close(c);
        } else {
            pe = c->stream.read(c->stream.ctx, c->rx, sizeof(c->rx), &got, 0);
            if (pe != CPH_ST_TIMEOUT && !(pe == CPH_ST_OK && got == 0)) {
                c->idle_dead++;
                cph_http1_close(c);
            }
        }
    }
    for (attempt = 0; attempt < 2; attempt++) {
        bool reused = c->connected, written = false, reusable = false;
        if (!c->connected) {
            uint32_t l = left_ms(&k), ct;
            cph_stream_err_t se;
            if (l == 0) {
                e = CPH_TR_TIMEOUT;
                break;
            }
            ct = l < c->cfg.connect_timeout_ms ? l : c->cfg.connect_timeout_ms;
            memcpy(c->host, host, strlen(host) + 1u);
            c->port = port;
            c->tls = tls;
            c->rx_pos = c->rx_len = 0;
            c->requests_on_conn = 0;
            c->connects++;
            se = c->stream.connect(c->stream.ctx, host, port, tls, ct);
            if (se != CPH_ST_OK) {
                c->stream.close(c->stream.ctx);
                e = map_connect(se);
                if (e == CPH_TR_CONNECT && left_ms(&k) == 0) {
                    e = CPH_TR_TIMEOUT;
                }
                break;
            }
            c->connected = true;
        } else {
            c->reuses++;
        }
        reset_resp(resp);
        k.eof = false;
        k.got_any = false;
        e = exchange(&k, path, &written, &reusable);
        if (e == CPH_TR_OK) {
            c->requests_on_conn++;
            if (!reusable) {
                cph_http1_close(c);
            }
            break;
        }
        cph_http1_close(c); /* every error / timeout / abort: never reuse a half-used connection */
        if (!(reused && !written && e == CPH_TR_IO && req->body_read == NULL && left_ms(&k) > 0)) {
            break; /* after the request was completely written it is never repeated (the server may act on it) */
        }
        c->stale_retries++; /* reused connection broke while the request was being written: one fresh try */
    }
    c->last_used = now_ms(c);
    resp->elapsed_ms = c->last_used - t0;
    /* on an error after the status line, http_status stays set for diagnostics; the error decides */
    resp->err = e;
    return e;
}

static cph_transport_err_t http1_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    return cph_http1_post((cph_http1_t *)ctx, req, resp);
}

cph_transport_t cph_http1_transport(cph_http1_t *c)
{
    cph_transport_t t;
    t.post = http1_post;
    t.ctx = c;
    return t;
}

/* ---- pool ---- */

cph_status_t cph_http1_pool_init(cph_http1_pool_t *p, const cph_http1_cfg_t *cfg, const cph_stream_t *streams,
                                 size_t count, cph_clock_t clock)
{
    size_t i;
    if (p == NULL || streams == NULL || count == 0 || count > CPH_HTTP1_POOL_MAX) {
        return CPH_ERR_ARG;
    }
    memset(p, 0, sizeof(*p));
    for (i = 0; i < count; i++) {
        cph_status_t st = cph_http1_init(&p->conn[i], cfg, streams[i], clock);
        if (st != CPH_OK) {
            return st;
        }
    }
    p->count = count;
    return CPH_OK;
}

void cph_http1_pool_close(cph_http1_pool_t *p)
{
    size_t i;
    if (p == NULL) {
        return;
    }
    for (i = 0; i < p->count; i++) {
        cph_http1_close(&p->conn[i]);
    }
}

static cph_transport_err_t pool_post(void *ctx, const cph_http_request_t *req, cph_http_response_t *resp)
{
    cph_http1_pool_t *p = (cph_http1_pool_t *)ctx;
    char host[CPH_HTTP1_HOST_MAX];
    const char *path;
    uint16_t port;
    bool tls;
    size_t i, pick = SIZE_MAX, idle = SIZE_MAX, lru = 0;
    if (p == NULL || p->count == 0 || !cph_http_initialised(req, resp) ||
        !cph_http1_parse_url(req->url, &tls, host, sizeof(host), &port, &path)) {
        if (resp != NULL) {
            resp->err = CPH_TR_BAD_ARG;
            resp->http_status = 0;
            resp->body_len = 0;
            if (resp->body != NULL && resp->body_cap > 0) {
                resp->body[0] = '\0';
            }
        }
        return CPH_TR_BAD_ARG;
    }
    for (i = 0; i < p->count; i++) {
        const cph_http1_t *c = &p->conn[i];
        if (c->connected && c->port == port && c->tls == tls && strcmp(c->host, host) == 0) {
            pick = i;
            break;
        }
        if (!c->connected && idle == SIZE_MAX) {
            idle = i;
        }
        if (c->last_used < p->conn[lru].last_used) {
            lru = i;
        }
    }
    if (pick == SIZE_MAX) {
        pick = idle != SIZE_MAX ? idle : lru;
    }
    return cph_http1_post(&p->conn[pick], req, resp);
}

cph_transport_t cph_http1_pool_transport(cph_http1_pool_t *p)
{
    cph_transport_t t;
    t.post = pool_post;
    t.ctx = p;
    return t;
}
