#include "fake_stream.h"

#include <stdio.h>
#include <string.h>

#include "cph_internal.h"

static uint32_t xs(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

static void rng_fill(void *ctx, uint8_t *buf, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        buf[i] = (uint8_t)xs((uint32_t *)ctx);
    }
}

cph_rng_t test_rng(uint32_t *state)
{
    cph_rng_t r;
    r.fill = rng_fill;
    r.ctx = state;
    return r;
}

void fs_init(fake_ws_server_t *s, uint32_t *now)
{
    memset(s, 0, sizeof(*s));
    s->now = now;
    s->seed = 1234567u;
    s->mask_ok = true;
    s->echo_close = true;
    s->client_close_code = -1;
}

void fs_push(fake_ws_server_t *s, const uint8_t *b, size_t n)
{
    if (s->in_len + n <= FS_IN_CAP) {
        memcpy(s->in + s->in_len, b, n);
        s->in_len += n;
    }
}

size_t fs_frame(uint8_t *out, uint8_t first_byte, const uint8_t *payload, size_t len)
{
    size_t n = 0, i;
    out[n++] = first_byte;
    if (len < 126) {
        out[n++] = (uint8_t)len;
    } else if (len <= 0xFFFF) {
        out[n++] = 126;
        out[n++] = (uint8_t)(len >> 8);
        out[n++] = (uint8_t)len;
    } else {
        out[n++] = 127;
        for (i = 0; i < 8; i++) {
            out[n++] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
        }
    }
    if (len > 0) {
        memcpy(out + n, payload, len);
    }
    return n + len;
}

size_t fs_text(uint8_t *out, const char *json)
{
    return fs_frame(out, 0x81, (const uint8_t *)json, strlen(json));
}

static void fire(fake_ws_server_t *s, size_t i)
{
    const fs_event_t *e = &s->events[i];
    s->fired[i] = true;
    if (e->bytes != NULL) {
        fs_push(s, e->bytes, e->len);
    }
    if (e->drop) {
        s->dropped = true;
    }
}

static void check_events(fake_ws_server_t *s, fs_trigger_t trig, const char *text)
{
    size_t i;
    if (s->silent) {
        return; /* a silent peer answers nothing after the handshake */
    }
    for (i = 0; i < s->nevents && i < FS_MAX_EVENTS; i++) {
        const fs_event_t *e = &s->events[i];
        if (s->fired[i] || e->trig != trig) {
            continue;
        }
        if (trig == FS_AFTER_AUDIO && s->audio_bytes < e->audio_bytes) {
            continue;
        }
        if (trig == FS_ON_TEXT && (text == NULL || strstr(text, e->text_contains) == NULL)) {
            continue;
        }
        fire(s, i);
        if (trig == FS_ON_TEXT) {
            break; /* one scripted answer per received text message */
        }
    }
}

static void do_handshake(fake_ws_server_t *s, size_t end)
{
    char key[64] = {0}, accept[29], resp[512];
    const char *k;
    size_t n = end < sizeof(s->request) - 1 ? end : sizeof(s->request) - 1;
    memcpy(s->request, s->out, n);
    s->request[n] = '\0';
    k = strstr(s->request, "Sec-WebSocket-Key: ");
    if (k != NULL) {
        size_t i = 0;
        k += 19;
        while (k[i] != '\r' && k[i] != '\0' && i < sizeof(key) - 1) {
            key[i] = k[i];
            i++;
        }
    }
    s->handshake_done = true;
    s->parsed = end;
    if (s->handshake_override != NULL) {
        fs_push(s, (const uint8_t *)s->handshake_override, strlen(s->handshake_override));
        return;
    }
    cph_ws_accept_for_key(key, accept);
    n = (size_t)snprintf(resp, sizeof(resp),
                         "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: %s\r\ndg-request-id: 0000\r\n\r\n",
                         accept);
    fs_push(s, (const uint8_t *)resp, n);
    check_events(s, FS_ON_HANDSHAKE, NULL);
}

static void parse_client_frames(fake_ws_server_t *s)
{
    for (;;) {
        const uint8_t *f = s->out + s->parsed;
        size_t avail = s->out_len - s->parsed, hl = 2, i;
        uint64_t len;
        uint8_t mask[4], op;
        if (avail < 2) {
            return;
        }
        len = f[1] & 0x7Fu;
        if (len == 126) {
            hl = 4;
        } else if (len == 127) {
            hl = 10;
        }
        if ((f[1] & 0x80u) == 0) {
            s->mask_ok = false;
        } else {
            hl += 4;
        }
        if (avail < hl) {
            return;
        }
        if (len == 126) {
            len = ((uint64_t)f[2] << 8) | f[3];
        } else if (len == 127) {
            len = 0;
            for (i = 0; i < 8; i++) {
                len = (len << 8) | f[2 + i];
            }
        }
        if (avail < hl + len) {
            return;
        }
        memcpy(mask, f + hl - 4, 4);
        op = f[0] & 0x0Fu;
        {
            uint8_t *p = (uint8_t *)f + hl;
            for (i = 0; i < len; i++) {
                p[i] ^= mask[i & 3u];
            }
            s->frames++;
            if (op == 2) {
                size_t c = s->audio_bytes < FS_IN_CAP ? FS_IN_CAP - s->audio_bytes : 0;
                if (c > len) {
                    c = (size_t)len;
                }
                memcpy(s->audio + s->audio_bytes, p, c);
                s->audio_bytes += (size_t)len;
                s->parsed += hl + (size_t)len;
                check_events(s, FS_AFTER_AUDIO, NULL);
                continue;
            }
            if (op == 1) {
                char t[1024];
                size_t tl = len < sizeof(t) - 1 ? (size_t)len : sizeof(t) - 1;
                memcpy(t, p, tl);
                t[tl] = '\0';
                if (strlen(s->texts) + tl + 2 < FS_TEXT_CAP) {
                    strcat(s->texts, t);
                    strcat(s->texts, "\n");
                }
                s->parsed += hl + (size_t)len;
                check_events(s, FS_ON_TEXT, t);
                continue;
            }
            if (op == 8) {
                s->client_close_code = len >= 2 ? (p[0] << 8) | p[1] : 1005;
                s->parsed += hl + (size_t)len;
                if (s->echo_close && !s->silent) {
                    uint8_t fr[8], pl[2];
                    pl[0] = (uint8_t)(s->client_close_code == 1005 ? 0x03 : (s->client_close_code >> 8));
                    pl[1] = (uint8_t)(s->client_close_code == 1005 ? 0xE8 : s->client_close_code);
                    fs_push(s, fr, fs_frame(fr, 0x88, pl, 2));
                    s->eof_after_drain = true;
                }
                continue;
            }
            s->parsed += hl + (size_t)len; /* ping / pong / other */
        }
    }
}

static cph_stream_err_t fs_connect(void *ctx, const char *host, uint16_t port, bool tls, uint32_t timeout_ms)
{
    fake_ws_server_t *s = (fake_ws_server_t *)ctx;
    (void)timeout_ms;
    s->connects++;
    if (s->connect_failures > 0) {
        s->connect_failures--;
        return CPH_ST_CONNECT;
    }
    if (s->now != NULL) {
        *s->now += s->connect_delay_ms;
    }
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->port = port;
    s->tls = tls;
    /* every connection starts fresh (keeps the script, resets the wire state) */
    s->in_len = s->in_pos = 0;
    s->out_len = s->parsed = 0;
    s->handshake_done = false;
    s->dropped = false;
    s->eof_after_drain = false;
    s->connected = true;
    return CPH_ST_OK;
}

static cph_stream_err_t fs_read(void *ctx, uint8_t *buf, size_t cap, size_t *got, uint32_t timeout_ms)
{
    fake_ws_server_t *s = (fake_ws_server_t *)ctx;
    size_t n;
    *got = 0;
    if (!s->connected) {
        return CPH_ST_IO;
    }
    if (s->in_pos >= s->in_len && s->flood != NULL && s->flood_done < s->flood_max && !s->dropped) {
        s->flood_done++;
        s->in_pos = s->in_len = 0; /* drained: reuse the queue */
        fs_push(s, s->flood, s->flood_len);
    }
    s->reads++;
    if (s->in_pos < s->in_len) {
        if (s->now != NULL && s->read_advance_ms != 0) {
            if (s->owed_ms == 0) {
                s->owed_ms = s->read_advance_ms;
            }
            if (timeout_ms < s->owed_ms) {
                *s->now += timeout_ms; /* the next bytes are not there yet: wait the read's timeout only */
                s->owed_ms -= timeout_ms;
                return CPH_ST_TIMEOUT;
            }
            *s->now += s->owed_ms;
            s->owed_ms = 0;
        }
        n = s->read_chunk != 0 ? s->read_chunk : 1 + xs(&s->seed) % 64u;
        if (n > cap) {
            n = cap;
        }
        if (n > s->in_len - s->in_pos) {
            n = s->in_len - s->in_pos;
        }
        memcpy(buf, s->in + s->in_pos, n);
        s->in_pos += n;
        *got = n;
        return CPH_ST_OK;
    }
    if (s->dropped || s->eof_after_drain) {
        return CPH_ST_CLOSED;
    }
    if (s->now != NULL) {
        *s->now += timeout_ms;
    }
    return CPH_ST_TIMEOUT;
}

static cph_stream_err_t fs_write(void *ctx, const uint8_t *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    fake_ws_server_t *s = (fake_ws_server_t *)ctx;
    size_t n = len;
    *written = 0;
    if (!s->connected || s->dropped) {
        return CPH_ST_IO;
    }
    if (s->tls_partial > 0 && s->handshake_done) {
        size_t k = s->tls_partial < len ? s->tls_partial : len;
        s->tls_partial = 0;
        if (s->out_len + k <= FS_OUT_CAP) {
            memcpy(s->out + s->out_len, buf, k);
            s->out_len += k;
        }
        if (s->now != NULL) {
            *s->now += timeout_ms;
        }
        return CPH_ST_TIMEOUT; /* part of the "record" is on the wire, the caller is told nothing was */
    }
    if (s->write_block && s->handshake_done) {
        if (s->now != NULL) {
            *s->now += timeout_ms;
        }
        return CPH_ST_TIMEOUT;
    }
    if (s->write_chunk != 0 && n > s->write_chunk) {
        n = s->write_chunk;
    }
    if (s->out_len + n > FS_OUT_CAP) {
        return CPH_ST_IO;
    }
    memcpy(s->out + s->out_len, buf, n);
    s->out_len += n;
    *written = n;
    if (!s->handshake_done) {
        size_t i;
        for (i = 3; i < s->out_len; i++) {
            if (memcmp(s->out + i - 3, "\r\n\r\n", 4) == 0) {
                do_handshake(s, i + 1);
                break;
            }
        }
    }
    if (s->handshake_done) {
        parse_client_frames(s);
    }
    return CPH_ST_OK;
}

static void fs_close(void *ctx)
{
    fake_ws_server_t *s = (fake_ws_server_t *)ctx;
    s->connected = false;
    s->closes++;
}

cph_stream_t fs_stream(fake_ws_server_t *s)
{
    cph_stream_t st;
    st.connect = fs_connect;
    st.read = fs_read;
    st.write = fs_write;
    st.close = fs_close;
    st.ctx = s;
    return st;
}
