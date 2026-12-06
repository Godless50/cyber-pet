#include <stdio.h>
#include <string.h>

#include "fake_http.h"

#define FH_MAX_REQS 64

static size_t g_req_end[FH_MAX_REQS]; /* end offsets of complete requests (per process; tests are serial) */
static size_t g_req_begin[FH_MAX_REQS];

void fh_init(fake_http_t *s, uint32_t *now, const fh_resp_t *script, size_t n)
{
    memset(s, 0, sizeof(*s));
    s->now = now;
    s->script = script;
    s->n = n;
    s->seed = 12345;
    s->connect_err = CPH_ST_CONNECT;
    memset(g_req_end, 0, sizeof(g_req_end));
    memset(g_req_begin, 0, sizeof(g_req_begin));
}

static uint32_t xs(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

static void note_timeout(fake_http_t *s, uint32_t t)
{
    if (t > s->max_timeout_ms) {
        s->max_timeout_ms = t;
    }
}

static cph_stream_err_t fh_connect(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    fake_http_t *s = (fake_http_t *)ctx;
    if (timeout_ms > s->max_connect_timeout_ms) {
        s->max_connect_timeout_ms = timeout_ms;
    }
    s->connects++;
    if (s->now != NULL) {
        *s->now += s->connect_delay_ms;
    }
    if (s->connect_failures > 0) {
        s->connect_failures--;
        return s->connect_err;
    }
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->port = port;
    s->tls = tls;
    s->connected = true;
    s->server_closed = false;
    s->cur = NULL;
    s->junk = NULL;
    s->req_start = s->req_len;
    return CPH_ST_OK;
}

static int ieq_prefix(const char *a, const char *b)
{
    for (; *b != '\0'; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') {
            x = (char)(x - 'A' + 'a');
        }
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

static void check_complete(fake_http_t *s)
{
    for (;;) {
        size_t i, head_end = 0, cl = 0;
        for (i = s->req_start; i + 3 < s->req_len; i++) {
            if (memcmp(s->req + i, "\r\n\r\n", 4) == 0) {
                head_end = i + 4;
                break;
            }
        }
        if (head_end == 0) {
            return;
        }
        for (i = s->req_start; i < head_end; i++) {
            if ((i == s->req_start || s->req[i - 1] == '\n') && ieq_prefix(s->req + i, "content-length:")) {
                size_t j = i + 15;
                while (s->req[j] == ' ') {
                    j++;
                }
                while (s->req[j] >= '0' && s->req[j] <= '9') {
                    cl = cl * 10u + (size_t)(s->req[j] - '0');
                    j++;
                }
            }
        }
        if (s->req_len < head_end + cl) {
            return;
        }
        if (s->requests < FH_MAX_REQS) {
            g_req_begin[s->requests] = s->req_start;
            g_req_end[s->requests] = head_end + cl;
        }
        s->requests++;
        s->req_start = head_end + cl;
        if (s->next < s->n) {
            s->cur = &s->script[s->next++];
            s->cur_pos = 0;
            s->cur_len = s->cur->len != 0 ? s->cur->len : strlen(s->cur->bytes);
            if (s->cur->close_on_request) {
                s->server_closed = true;
                s->cur = NULL;
            } else if (s->cur->no_answer) {
                s->cur = NULL;
            }
        } else {
            s->cur = NULL;
        }
    }
}

static cph_stream_err_t fh_read(void *ctx, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms)
{
    fake_http_t *s = (fake_http_t *)ctx;
    *got = 0;
    note_timeout(s, timeout_ms);
    if (!s->connected) {
        return CPH_ST_IO;
    }
    if (s->cur != NULL) {
        size_t lim = s->cur_len;
        bool stalled = s->cur->stall_at != 0 && s->cur_pos >= s->cur->stall_at;
        if (s->cur->drop_at != 0 && s->cur->drop_at < lim) {
            lim = s->cur->drop_at;
        }
        if (s->cur->stall_at != 0 && s->cur->stall_at < lim) {
            lim = s->cur->stall_at;
        }
        if (!stalled && s->cur_pos < lim && s->now != NULL && s->read_advance_ms != 0) {
            if (s->owed_ms == 0) {
                s->owed_ms = s->read_advance_ms;
            }
            if (timeout_ms < s->owed_ms) {
                *s->now += timeout_ms; /* the chunk is not there yet: the read waits its timeout only */
                s->owed_ms -= timeout_ms;
                return CPH_ST_TIMEOUT;
            }
            *s->now += s->owed_ms;
            s->owed_ms = 0;
        }
        if (!stalled && s->cur_pos < lim) {
            size_t n = s->read_chunk != 0 ? s->read_chunk : 1u + xs(&s->seed) % 64u;
            if (n > cap) {
                n = cap;
            }
            if (n > lim - s->cur_pos) {
                n = lim - s->cur_pos;
            }
            memcpy(buf, s->cur->bytes + s->cur_pos, n);
            s->cur_pos += n;
            *got = n;
            if (s->cur_pos >= s->cur_len) {
                if (s->cur->close_after || s->close_idle) {
                    s->server_closed = true;
                }
                s->junk = s->cur->after;
                s->cur = NULL;
            }
            return CPH_ST_OK;
        }
        if (!stalled && s->cur->drop_at != 0 && s->cur_pos >= s->cur->drop_at) {
            s->server_closed = true;
            s->cur = NULL;
        }
    }
    if (s->cur == NULL && s->junk != NULL && s->junk[0] != '\0') {
        size_t n = strlen(s->junk);
        if (n > cap) {
            n = cap;
        }
        memcpy(buf, s->junk, n);
        s->junk += n;
        *got = n;
        return CPH_ST_OK;
    }
    if (s->server_closed) {
        return CPH_ST_CLOSED;
    }
    if (s->now != NULL) {
        *s->now += timeout_ms;
    }
    return CPH_ST_TIMEOUT;
}

static cph_stream_err_t fh_write(void *ctx, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    fake_http_t *s = (fake_http_t *)ctx;
    size_t n = len;
    *written = 0;
    note_timeout(s, timeout_ms);
    if (!s->connected) {
        return CPH_ST_IO;
    }
    if (s->write_fail_next > 0) {
        s->write_fail_next--;
        return CPH_ST_IO;
    }
    if (s->write_block) {
        if (s->now != NULL) {
            *s->now += timeout_ms;
        }
        return CPH_ST_TIMEOUT;
    }
    if (s->write_chunk != 0 && n > s->write_chunk) {
        n = s->write_chunk;
    }
    *written = n;
    if (s->server_closed) {
        return CPH_ST_OK; /* lands in a dead socket; the client notices on read */
    }
    if (s->req_len + n > FH_REQ_CAP) {
        return CPH_ST_IO;
    }
    memcpy(s->req + s->req_len, buf, n);
    s->req_len += n;
    check_complete(s);
    return CPH_ST_OK;
}

static void fh_close(void *ctx)
{
    fake_http_t *s = (fake_http_t *)ctx;
    if (s->connected) {
        s->closes++;
    }
    s->connected = false;
    s->cur = NULL;
}

cph_stream_t fh_stream(fake_http_t *s)
{
    cph_stream_t st;
    st.connect = fh_connect;
    st.read = fh_read;
    st.write = fh_write;
    st.close = fh_close;
    st.ctx = s;
    return st;
}

bool fh_request(const fake_http_t *s, size_t k, char *out, size_t cap)
{
    size_t n;
    if (k >= s->requests || k >= FH_MAX_REQS) {
        return false;
    }
    n = g_req_end[k] - g_req_begin[k];
    if (n + 1 > cap) {
        n = cap - 1;
    }
    memcpy(out, s->req + g_req_begin[k], n);
    out[n] = '\0';
    return true;
}
