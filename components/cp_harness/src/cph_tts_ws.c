#include <string.h>

#include "cph_internal.h"
#include "cph_tts_ws.h"
#include "cph_utf8.h"

void cph_tts_ws_cfg_defaults(cph_tts_ws_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->magic = CPH_CFG_MAGIC;
    c->host = "api.elevenlabs.io";
    c->port = 443;
    c->tls = true;
    c->api_key = "";
    c->voice_id = "";
    c->model_id = "eleven_flash_v2_5";
    c->language_code = "ru";
    c->output_format = "pcm_16000";
    c->format = cph_pcm_default();
    c->inactivity_timeout_s = 20;
    c->stability = -1.0f;
    c->similarity_boost = -1.0f;
    c->style = -1.0f;
    c->speed = -1.0f;
    c->extra_query = "";
    c->connect_timeout_ms = 3000;
    c->write_timeout_ms = 300;
    c->keepalive_ms = 15000;
    c->first_audio_timeout_ms = 2500;
    c->max_message = CPH_TTS_WS_MAX_MESSAGE;
}

static bool token_ok(const char *s, size_t max, bool allow_empty)
{
    size_t i, n;
    if (s == NULL) {
        return false;
    }
    n = strlen(s);
    if (n > max || (!allow_empty && n == 0)) {
        return false;
    }
    for (i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
              ch == '-' || ch == '.')) {
            return false;
        }
    }
    return true;
}

static bool query_ok(const char *s)
{
    size_t i, n;
    if (s == NULL) {
        return false;
    }
    n = strlen(s);
    if (n > 200) {
        return false;
    }
    for (i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch <= 0x20u || ch >= 0x7Fu || ch == '#') {
            return false;
        }
    }
    return true;
}

static bool header_value_ok(const char *s, size_t max)
{
    size_t i, n;
    if (s == NULL) {
        return false;
    }
    n = strlen(s);
    if (n > max) {
        return false;
    }
    for (i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch <= 0x20u || ch >= 0x7Fu) {
            return false;
        }
    }
    return true;
}

static bool vs_ok(float v, float lo, float hi)
{
    return v < 0.0f || (v >= lo && v <= hi);
}

cph_status_t cph_tts_ws_cfg_validate(const cph_tts_ws_cfg_t *c)
{
    size_t i, fb;
    if (c == NULL || c->magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    fb = cph_pcm_frame_bytes(c->format);
    if (!header_value_ok(c->host, 128) || c->host[0] == '\0' || strchr(c->host, '/') != NULL || c->port == 0 ||
        !header_value_ok(c->api_key, 400) || !token_ok(c->voice_id, 64, false) || !token_ok(c->model_id, 64, false) ||
        !token_ok(c->language_code, 16, true) || !token_ok(c->output_format, 32, false) || fb == 0 || fb > 8u ||
        c->inactivity_timeout_s > 180 || !query_ok(c->extra_query) || c->connect_timeout_ms < 100 ||
        c->connect_timeout_ms > 60000 || c->write_timeout_ms < 10 || c->write_timeout_ms > 10000 ||
        c->first_audio_timeout_ms > 60000 ||
        c->keepalive_ms < 1000 || c->keepalive_ms > 170000 || c->max_message < 4096u ||
        c->max_message > 16u * 1024u * 1024u || !vs_ok(c->stability, 0.0f, 1.0f) ||
        !vs_ok(c->similarity_boost, 0.0f, 1.0f) || !vs_ok(c->style, 0.0f, 1.0f) || !vs_ok(c->speed, 0.7f, 1.2f)) {
        return CPH_ERR_CONFIG;
    }
    for (i = 0; i < 4; i++) {
        if (c->chunk_schedule[i] != 0 && (c->chunk_schedule[i] < 50 || c->chunk_schedule[i] > 500)) {
            return CPH_ERR_CONFIG; /* AsyncAPI: "Each item should be in the range 50-500" */
        }
    }
    if (!c->tls && c->api_key[0] != '\0' && !c->allow_insecure) {
        return CPH_ERR_CONFIG;
    }
    return CPH_OK;
}

cph_status_t cph_tts_ws_build_path(const cph_tts_ws_cfg_t *c, char *out, size_t cap)
{
    cph_sbuf_t b;
    if (cph_tts_ws_cfg_validate(c) != CPH_OK) {
        return CPH_ERR_CONFIG;
    }
    cph_sbuf_init(&b, out, cap);
    cph_sbuf_put(&b, "/v1/text-to-speech/");
    cph_sbuf_put(&b, c->voice_id);
    cph_sbuf_put(&b, "/stream-input?model_id=");
    cph_sbuf_put(&b, c->model_id);
    if (c->language_code[0] != '\0') {
        cph_sbuf_put(&b, "&language_code=");
        cph_sbuf_put(&b, c->language_code);
    }
    cph_sbuf_put(&b, "&output_format=");
    cph_sbuf_put(&b, c->output_format);
    if (c->inactivity_timeout_s != 0) {
        cph_sbuf_put(&b, "&inactivity_timeout=");
        cph_sbuf_put_uint(&b, c->inactivity_timeout_s);
    }
    if (c->auto_mode) {
        cph_sbuf_put(&b, "&auto_mode=true");
    }
    if (c->extra_query[0] != '\0') {
        cph_sbuf_putc(&b, '&');
        cph_sbuf_put(&b, c->extra_query);
    }
    return cph_sbuf_finish(&b) > 0 ? CPH_OK : CPH_ERR_NO_SPACE;
}

/* x.yy without floating-point printf (values 0..2) */
static void put_fixed2(cph_sbuf_t *b, float v)
{
    uint32_t h = (uint32_t)(v * 100.0f + 0.5f);
    cph_sbuf_put_uint(b, h / 100u);
    cph_sbuf_putc(b, '.');
    cph_sbuf_putc(b, (char)('0' + (h / 10u) % 10u));
    cph_sbuf_putc(b, (char)('0' + h % 10u));
}

static void put_vs(cph_sbuf_t *b, const char *name, float v, bool *first)
{
    if (v < 0.0f) {
        return;
    }
    cph_sbuf_put(b, *first ? "\"" : ",\"");
    cph_sbuf_put(b, name);
    cph_sbuf_put(b, "\":");
    put_fixed2(b, v);
    *first = false;
}

size_t cph_tts_ws_build_init(const cph_tts_ws_cfg_t *c, char *out, size_t cap)
{
    cph_sbuf_t b;
    bool first = true;
    size_t i;
    cph_sbuf_init(&b, out, cap);
    cph_sbuf_put(&b, "{\"text\":\" \"");
    if (c->stability >= 0.0f || c->similarity_boost >= 0.0f || c->style >= 0.0f || c->speed >= 0.0f) {
        cph_sbuf_put(&b, ",\"voice_settings\":{");
        put_vs(&b, "stability", c->stability, &first);
        put_vs(&b, "similarity_boost", c->similarity_boost, &first);
        put_vs(&b, "style", c->style, &first);
        put_vs(&b, "speed", c->speed, &first);
        cph_sbuf_putc(&b, '}');
    }
    if (c->chunk_schedule[0] != 0) {
        cph_sbuf_put(&b, ",\"generation_config\":{\"chunk_length_schedule\":[");
        for (i = 0; i < 4 && c->chunk_schedule[i] != 0; i++) {
            if (i > 0) {
                cph_sbuf_putc(&b, ',');
            }
            cph_sbuf_put_uint(&b, c->chunk_schedule[i]);
        }
        cph_sbuf_put(&b, "]}");
    }
    cph_sbuf_putc(&b, '}');
    return cph_sbuf_finish(&b);
}

/* ---- incremental scanner of a server message ---- */

void cph_tws_scan_init(cph_tws_scan_t *s, void (*on_audio)(void *user, const uint8_t *pcm, size_t len), void *user)
{
    memset(s, 0, sizeof(*s));
    s->on_audio = on_audio;
    s->user = user;
}

static void out_flush(cph_tws_scan_t *s)
{
    if (s->out_len > 0 && s->on_audio != NULL) {
        s->on_audio(s->user, s->out, s->out_len);
    }
    s->out_len = 0;
}

static int b64val(uint8_t c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static void b64_char(cph_tws_scan_t *s, uint8_t c)
{
    if (s->b64_bad) {
        return;
    }
    if (c == '=') {
        if (s->quad_len < 2) {
            s->b64_bad = true; /* '=' only in the last two positions of a quad */
            return;
        }
        s->pads++;
        s->quad[s->quad_len++] = 0;
    } else {
        int v = b64val(c);
        if (v < 0 || s->pads > 0 || s->b64_pad) {
            s->b64_bad = true; /* not base64, or data after padding */
            return;
        }
        s->quad[s->quad_len++] = (uint8_t)v;
    }
    if (s->quad_len == 4) {
        uint32_t w = ((uint32_t)s->quad[0] << 18) | ((uint32_t)s->quad[1] << 12) | ((uint32_t)s->quad[2] << 6) | s->quad[3];
        size_t n = 3u - s->pads, k;
        uint8_t bytes[3];
        bytes[0] = (uint8_t)(w >> 16);
        bytes[1] = (uint8_t)(w >> 8);
        bytes[2] = (uint8_t)w;
        if (s->pads > 0) {
            s->b64_pad = true; /* the padded quad ends the base64 text */
        }
        s->quad_len = 0;
        s->pads = 0;
        for (k = 0; k < n; k++) {
            if (s->out_len == sizeof(s->out)) {
                out_flush(s);
            }
            s->out[s->out_len++] = bytes[k];
        }
        s->audio_bytes += n;
    }
}

static void begin_value(cph_tws_scan_t *s, char c)
{
    bool known = !s->key_overflow;
    s->target = 0;
    if (c == '"') {
        if (known && strcmp(s->key, "audio") == 0) {
            s->target = 1;
        } else if (known && (strcmp(s->key, "message") == 0 || strcmp(s->key, "error") == 0)) {
            s->target = 2;
            s->has_error = true;
        }
        s->state = CPH_TWS_SC_STR;
        s->esc = false;
        return;
    }
    if (c == '{' || c == '[') {
        if (known && strcmp(s->key, "error") == 0) {
            s->has_error = true; /* {"error":{...}} */
        }
        s->state = CPH_TWS_SC_NESTED;
        s->depth = 1;
        s->in_str = false;
        s->esc = false;
        return;
    }
    s->state = CPH_TWS_SC_SCALAR;
    s->target = known && strcmp(s->key, "isFinal") == 0 ? 3 : 0;
    s->scalar_len = 0;
    s->scalar[s->scalar_len++] = c;
}

static void end_scalar(cph_tws_scan_t *s)
{
    s->scalar[s->scalar_len < sizeof(s->scalar) ? s->scalar_len : sizeof(s->scalar) - 1] = '\0';
    if (s->target == 3 && strcmp(s->scalar, "true") == 0) {
        s->is_final = true;
    }
    s->target = 0;
}

void cph_tws_scan_feed(cph_tws_scan_t *s, const uint8_t *d, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        char c = (char)d[i];
        bool ws = c == ' ' || c == '\t' || c == '\r' || c == '\n';
        switch (s->state) {
        case CPH_TWS_SC_BEFORE:
            if (c == '{') {
                s->state = CPH_TWS_SC_KEY_OR_END;
            } else if (!ws) {
                s->state = CPH_TWS_SC_ERROR;
            }
            break;
        case CPH_TWS_SC_KEY_OR_END:
            if (c == '"') {
                s->state = CPH_TWS_SC_KEY;
                s->key_len = 0;
                s->key[0] = '\0';
                s->key_overflow = false;
                s->esc = false;
            } else if (c == '}') {
                s->state = CPH_TWS_SC_DONE;
            } else if (!ws) {
                s->state = CPH_TWS_SC_ERROR;
            }
            break;
        case CPH_TWS_SC_KEY:
            if (s->esc) {
                s->esc = false;
                s->key_overflow = true; /* escaped key: never one of ours */
            } else if (c == '\\') {
                s->esc = true;
            } else if (c == '"') {
                s->state = CPH_TWS_SC_COLON;
            } else if (s->key_len + 1 < sizeof(s->key)) {
                s->key[s->key_len++] = c;
                s->key[s->key_len] = '\0';
            } else {
                s->key_overflow = true;
            }
            break;
        case CPH_TWS_SC_COLON:
            if (c == ':') {
                s->state = CPH_TWS_SC_VALUE;
            } else if (!ws) {
                s->state = CPH_TWS_SC_ERROR;
            }
            break;
        case CPH_TWS_SC_VALUE:
            if (!ws) {
                begin_value(s, c);
            }
            break;
        case CPH_TWS_SC_STR:
            if (s->esc) {
                s->esc = false;
                if (s->target == 1) {
                    if (c == '/') {
                        b64_char(s, '/'); /* JSON may escape '/' */
                    } else {
                        s->b64_bad = true;
                    }
                } else if (s->target == 2 && s->error_len + 1 < sizeof(s->error)) {
                    s->error[s->error_len++] = c == 'n' ? ' ' : (c == 'u' ? '?' : c);
                    s->error[s->error_len] = '\0';
                }
            } else if (c == '\\') {
                s->esc = true;
            } else if (c == '"') {
                s->state = CPH_TWS_SC_AFTER;
                s->target = 0;
            } else if (s->target == 1) {
                b64_char(s, (uint8_t)c);
            } else if (s->target == 2 && s->error_len + 1 < sizeof(s->error)) {
                s->error[s->error_len++] = (unsigned char)c < 0x20u ? ' ' : c;
                s->error[s->error_len] = '\0';
            }
            break;
        case CPH_TWS_SC_SCALAR:
            if (c == ',' || c == '}' || ws) {
                end_scalar(s);
                s->state = c == ',' ? CPH_TWS_SC_KEY_OR_END : (c == '}' ? CPH_TWS_SC_DONE : CPH_TWS_SC_AFTER);
            } else if (s->scalar_len + 1 < sizeof(s->scalar)) {
                s->scalar[s->scalar_len++] = c;
            } else {
                s->target = 0; /* too long to be true / false / null */
            }
            break;
        case CPH_TWS_SC_NESTED:
            if (s->in_str) {
                if (s->esc) {
                    s->esc = false;
                } else if (c == '\\') {
                    s->esc = true;
                } else if (c == '"') {
                    s->in_str = false;
                }
            } else if (c == '"') {
                s->in_str = true;
            } else if (c == '{' || c == '[') {
                if (++s->depth > 64u) {
                    s->state = CPH_TWS_SC_ERROR;
                }
            } else if (c == '}' || c == ']') {
                if (--s->depth == 0) {
                    s->state = CPH_TWS_SC_AFTER;
                }
            }
            break;
        case CPH_TWS_SC_AFTER:
            if (c == ',') {
                s->state = CPH_TWS_SC_KEY_OR_END;
            } else if (c == '}') {
                s->state = CPH_TWS_SC_DONE;
            } else if (!ws) {
                s->state = CPH_TWS_SC_ERROR;
            }
            break;
        case CPH_TWS_SC_DONE:
            if (!ws) {
                s->state = CPH_TWS_SC_ERROR;
            }
            break;
        case CPH_TWS_SC_ERROR:
            return;
        }
    }
}

bool cph_tws_scan_finish(cph_tws_scan_t *s)
{
    bool ok = s->state == CPH_TWS_SC_DONE && !s->b64_bad && s->quad_len == 0 && !s->has_error;
    if (ok) {
        out_flush(s);
    } else {
        s->out_len = 0; /* an invalid / error message: its undelivered decoded tail is discarded */
    }
    return ok || (s->has_error && s->state == CPH_TWS_SC_DONE);
}

/* ---- session ---- */

static uint32_t now_ms(const cph_tts_ws_t *s)
{
    return s->clock.now_ms(s->clock.ctx);
}

/* Pending PCM -> sink, whole frames, honouring space(); deadline in the past = what fits now.
 * Returns false when the sink refused (audio dropped). */
static bool flush_pending(cph_tts_ws_t *s, uint32_t deadline)
{
    size_t whole = s->pend_len - s->pend_len % s->frame, done = 0;
    cph_sink_result_t r;
    if (s->sink == NULL || whole == 0) {
        return true;
    }
    r = cph_sink_put(s->sink, s->pend, whole, s->frame, s->clock, deadline, &done);
    if (done > 0) {
        if (s->first_audio_at == 0) {
            s->first_audio_at = now_ms(s);
            if (s->first_audio_at == 0) {
                s->first_audio_at = 1;
            }
        }
        s->audio_bytes += done;
        memmove(s->pend, s->pend + done, s->pend_len - done);
        s->pend_len -= done;
    }
    if (r == CPH_SINK_REFUSED) {
        s->sink_refused = true;
        s->pend_len = 0;
        return false;
    }
    return true;
}

/* decoded audio -> pending buffer -> sink (back-pressure: while audio is pending the socket is not read) */
static void deliver(void *user, const uint8_t *pcm, size_t len)
{
    cph_tts_ws_t *s = (cph_tts_ws_t *)user;
    if (s->sink == NULL || s->sink_refused) {
        return;
    }
    if (s->pend_len + len > sizeof(s->pend)) {
        /* cannot happen: the gate allows a socket read only with an empty buffer, and one read
         * (<= 2048 bytes of base64) decodes to <= 1536 bytes; counted, never silent */
        s->overflow_dropped += len;
        s->sink_refused = true;
        return;
    }
    memcpy(s->pend + s->pend_len, pcm, len);
    s->pend_len += len;
    (void)flush_pending(s, now_ms(s));
}

static bool read_gate(void *user)
{
    cph_tts_ws_t *s = (cph_tts_ws_t *)user;
    if (s->pend_len >= s->frame) {
        (void)flush_pending(s, now_ms(s));
    }
    return s->pend_len < s->frame || s->sink == NULL || s->sink_refused;
}

static void on_ws_data(void *user, const uint8_t *d, size_t n)
{
    cph_tts_ws_t *s = (cph_tts_ws_t *)user;
    if (s->ws.parser.msg_opcode != CPH_WS_OP_TEXT) {
        return; /* binary frames are not part of this protocol: ignored, never decoded or played */
    }
    cph_tws_scan_feed(&s->scan, d, n);
}

static cph_ws_err_t send_raw(cph_tts_ws_t *s, const char *json, size_t len)
{
    cph_ws_err_t e = cph_ws_send(&s->ws, CPH_WS_OP_TEXT, (const uint8_t *)json, len, s->cfg.write_timeout_ms);
    if (e == CPH_WS_OK) {
        s->last_send_ms = now_ms(s);
    } else if (e != CPH_WS_TIMEOUT) {
        s->open = false;
        s->last_err = e;
    }
    return e;
}

cph_ws_err_t cph_tts_ws_open(cph_tts_ws_t *s, const cph_tts_ws_cfg_t *cfg, cph_stream_t stream, cph_rng_t rng,
                             cph_clock_t clock)
{
    cph_header_t h[1];
    size_t nh = 0, il;
    uint32_t t0;
    cph_ws_err_t e;
    if (s == NULL || cfg == NULL || clock.now_ms == NULL) {
        return CPH_WS_BAD_ARG;
    }
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->clock = clock;
    s->frame = cph_pcm_frame_bytes(cfg->format);
    if (cph_tts_ws_build_path(cfg, s->path, sizeof(s->path)) != CPH_OK) {
        s->last_err = CPH_WS_BAD_ARG;
        return CPH_WS_BAD_ARG;
    }
    if (cfg->api_key[0] != '\0') {
        h[0].name = "xi-api-key";
        h[0].value = cfg->api_key;
        h[0].secret = true;
        nh = 1;
    }
    t0 = now_ms(s);
    e = cph_ws_connect(&s->ws, stream, rng, clock, cfg->host, cfg->port, cfg->tls, s->path, h, nh, 0,
                       cfg->connect_timeout_ms);
    if (e != CPH_WS_OK) {
        s->last_err = e;
        return e;
    }
    cph_ws_set_stream_sink(&s->ws, on_ws_data, s, cfg->max_message);
    cph_ws_set_read_gate(&s->ws, read_gate, s);
    cph_tws_scan_init(&s->scan, deliver, s);
    il = cph_tts_ws_build_init(cfg, s->tx, sizeof(s->tx));
    s->open = true;
    e = il == 0 ? CPH_WS_BAD_ARG : send_raw(s, s->tx, il);
    if (e != CPH_WS_OK) {
        cph_ws_abort(&s->ws);
        s->open = false;
        s->last_err = e;
        return e;
    }
    s->open_ms = now_ms(s) - t0;
    return CPH_WS_OK;
}

/* JSON string body: '"' and '\\' escaped, control characters as \\u00XX */
static void put_json_str(cph_sbuf_t *b, const char *t, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)t[i];
        if (c == '"' || c == '\\') {
            cph_sbuf_putc(b, '\\');
            cph_sbuf_putc(b, (char)c);
        } else if (c < 0x20u) {
            cph_sbuf_put(b, "\\u00");
            cph_sbuf_putc(b, hex[c >> 4]);
            cph_sbuf_putc(b, hex[c & 15u]);
        } else {
            cph_sbuf_putc(b, (char)c);
        }
    }
}

cph_ws_err_t cph_tts_ws_send_text(cph_tts_ws_t *s, const char *text, size_t len, bool flush)
{
    cph_sbuf_t b;
    size_t n;
    cph_ws_err_t e;
    if (s == NULL || text == NULL || len == 0 || len > 1000 || !cph_utf8_valid(text, len, NULL) ||
        memchr(text, '\0', len) != NULL) {
        return CPH_WS_BAD_ARG;
    }
    if (!s->open) {
        return s->last_err != CPH_WS_OK ? s->last_err : CPH_WS_CLOSED;
    }
    cph_sbuf_init(&b, s->tx, sizeof(s->tx));
    cph_sbuf_put(&b, "{\"text\":\"");
    put_json_str(&b, text, len);
    if (text[len - 1] != ' ') {
        cph_sbuf_putc(&b, ' '); /* "Should always end with a single space string" (AsyncAPI SendText) */
    }
    cph_sbuf_put(&b, flush ? "\",\"flush\":true}" : "\"}");
    n = cph_sbuf_finish(&b);
    if (n == 0) {
        return CPH_WS_BAD_ARG;
    }
    e = send_raw(s, s->tx, n);
    if (e == CPH_WS_OK) {
        if (s->first_text_at == 0) {
            s->first_text_at = now_ms(s);
        }
        s->texts++;
        s->text_bytes += len;
    }
    return e;
}

/* One received message: scanner verdict -> session state. */
static cph_ws_err_t end_message(cph_tts_ws_t *s, const cph_ws_message_t *m)
{
    bool ok;
    s->messages++;
    if (m->type != CPH_WS_OP_TEXT) {
        s->binary_ignored++;
        cph_tws_scan_init(&s->scan, deliver, s);
        return CPH_WS_OK; /* binary frames are not part of this protocol: ignored (counted) */
    }
    ok = cph_tws_scan_finish(&s->scan);
    if (s->scan.has_error) {
        s->server_error = true;
        memcpy(s->error, s->scan.error, sizeof(s->error));
    }
    if (s->scan.is_final) {
        s->final_seen = true;
    }
    if (ok && s->scan.audio_bytes > 0) {
        s->audio_messages++;
    }
    cph_tws_scan_init(&s->scan, deliver, s);
    if (!ok) {
        s->server_error = true;
        if (s->error[0] == '\0') {
            memcpy(s->error, "unreadable message", 19);
        }
    }
    if (s->server_error) {
        s->sink = NULL; /* nothing that arrives during the close drain reaches the speaker */
        (void)cph_ws_close(&s->ws, 1000, 300);
        s->open = false;
        s->last_err = CPH_WS_PROTOCOL;
        return CPH_WS_PROTOCOL;
    }
    return CPH_WS_OK;
}

cph_ws_err_t cph_tts_ws_poll(cph_tts_ws_t *s, const cph_audio_sink_t *sink, uint32_t timeout_ms)
{
    cph_ws_message_t m;
    cph_ws_err_t e;
    bool any = false;
    uint32_t deadline;
    if (s == NULL) {
        return CPH_WS_BAD_ARG;
    }
    if (!s->open) {
        return s->last_err != CPH_WS_OK ? s->last_err : CPH_WS_CLOSED;
    }
    s->sink = sink;
    if (!s->end_sent && now_ms(s) - s->last_send_ms >= s->cfg.keepalive_ms) {
        /* keep the session alive while the LLM is still thinking [НЕ ПРОВЕРЕНО: " " resets the timer] */
        e = send_raw(s, "{\"text\":\" \"}", 12);
        if (e == CPH_WS_OK) {
            s->keepalives++;
        } else if (e != CPH_WS_TIMEOUT) {
            return e;
        }
    }
    deadline = now_ms(s) + timeout_ms;
    for (;;) {
        int32_t left = (int32_t)(deadline - now_ms(s));
        if (s->cfg.first_audio_timeout_ms != 0 && s->first_text_at != 0 && s->first_audio_at == 0 &&
            now_ms(s) - s->first_text_at >= s->cfg.first_audio_timeout_ms) {
            /* review 3 #2: a socket that takes text but sends no audio is a failure, early */
            s->sink = NULL;
            cph_ws_abort(&s->ws);
            s->open = false;
            memcpy(s->error, "no audio in time", 17);
            s->no_audio_in_time = true;
            s->last_err = CPH_WS_IO;
            return CPH_WS_IO;
        }
        if (s->pend_len >= s->frame && s->sink != NULL && !s->sink_refused) {
            /* the sink is full: wait for space (bounded by this call), the socket stays unread */
            (void)flush_pending(s, left > 0 ? deadline : now_ms(s));
            if (s->pend_len >= s->frame) {
                return any ? CPH_WS_OK : CPH_WS_TIMEOUT;
            }
        }
        {
            uint32_t lim = left > 0 ? (uint32_t)left : 0u;
            bool fa_armed = s->cfg.first_audio_timeout_ms != 0 && s->first_text_at != 0 && s->first_audio_at == 0;
            if (fa_armed) {
                /* never wait past the first-audio limit: it is checked at the top of the loop */
                uint32_t fa_left = s->cfg.first_audio_timeout_ms - (now_ms(s) - s->first_text_at);
                lim = fa_left < lim ? fa_left : lim;
            }
            e = cph_ws_recv(&s->ws, &m, lim);
            if (e == CPH_WS_TIMEOUT) {
                if ((left > 0 && s->pend_len >= s->frame) || (fa_armed && lim < (uint32_t)(left > 0 ? left : 0))) {
                    continue; /* gated: wait for the sink above / re-check the first-audio limit */
                }
                return any ? CPH_WS_OK : CPH_WS_TIMEOUT;
            }
        }
        if (e != CPH_WS_OK) {
            s->open = false;
            s->last_err = e;
            if (e == CPH_WS_CLOSED && s->ws.close_code != 1000 && s->error[0] == '\0') {
                memcpy(s->error, "closed by the server", 21);
            }
            return e;
        }
        any = true;
        e = end_message(s, &m);
        if (e != CPH_WS_OK || s->final_seen) {
            return e;
        }
        if ((int32_t)(deadline - now_ms(s)) <= 0) {
            return CPH_WS_OK;
        }
    }
}

cph_ws_err_t cph_tts_ws_finish(cph_tts_ws_t *s, const cph_audio_sink_t *sink, uint32_t timeout_ms)
{
    uint32_t deadline;
    cph_ws_err_t e;
    if (s == NULL) {
        return CPH_WS_BAD_ARG;
    }
    if (!s->open) {
        return s->last_err != CPH_WS_OK ? s->last_err : CPH_WS_CLOSED;
    }
    deadline = now_ms(s) + timeout_ms;
    if (!s->end_sent) {
        e = send_raw(s, "{\"text\":\"\"}", 11); /* CloseConnection: end of input */
        if (e != CPH_WS_OK) {
            return e;
        }
        s->end_sent = true;
    }
    while (!s->final_seen) {
        int32_t left = (int32_t)(deadline - now_ms(s));
        if (left <= 0) {
            cph_ws_abort(&s->ws);
            s->open = false;
            s->last_err = CPH_WS_TIMEOUT;
            return CPH_WS_TIMEOUT;
        }
        e = cph_tts_ws_poll(s, sink, (uint32_t)left);
        if (e == CPH_WS_TIMEOUT && s->pend_len >= s->frame && s->sink != NULL && s->sink->wait == NULL) {
            /* a full sink that cannot be waited for: the rest of the audio is dropped (partial) */
            s->sink_refused = true;
            s->pend_len = 0;
        }
        if (e != CPH_WS_OK && e != CPH_WS_TIMEOUT) {
            /* review 3 #9: completion is isFinal (AsyncAPI FinalOutput: "Indicates if the generation is
             * complete"). A close - even 1000 - without it is an incomplete reply (the caller marks the
             * speech partial); the SDK's generator ends quietly on 1000, we do not guess. */
            s->sink = NULL;
            return e;
        }
    }
    if (s->pend_len >= s->frame) {
        (void)flush_pending(s, deadline);
        if (s->pend_len >= s->frame) {
            s->sink_refused = true; /* the sink did not take the end in time: dropped */
        }
    }
    if (s->pend_len > 0) {
        s->dropped_tail = s->pend_len % s->frame != 0; /* half a frame at the very end is dropped */
        s->pend_len = 0;
    }
    (void)cph_ws_close(&s->ws, 1000, 500);
    s->open = false;
    return CPH_WS_OK;
}

void cph_tts_ws_close_unused(cph_tts_ws_t *s)
{
    if (s == NULL || !s->open) {
        return;
    }
    /* no text was sent: end of input right away, nothing to generate, then a normal close */
    if (!s->end_sent && send_raw(s, "{\"text\":\"\"}", 11) == CPH_WS_OK) {
        s->end_sent = true;
    }
    if (s->open) {
        (void)cph_ws_close(&s->ws, 1000, 300);
    }
    s->open = false;
}

void cph_tts_ws_abort(cph_tts_ws_t *s)
{
    if (s == NULL) {
        return;
    }
    cph_ws_abort(&s->ws);
    s->open = false;
}
