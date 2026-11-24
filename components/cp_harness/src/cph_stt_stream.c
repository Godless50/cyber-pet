#include <string.h>

#include "cph_internal.h"
#include "cph_stt_stream.h"
#include "cph_utf8.h"

void cph_stt_stream_cfg_defaults(cph_stt_stream_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->host = "api.deepgram.com";
    cfg->port = 443;
    cfg->tls = true;
    cfg->path = "/v1/listen";
    cfg->api_key = "";
    cfg->auth_scheme = "Token";
    cfg->model = "nova-3";
    cfg->language = "ru";
    cfg->format = cph_pcm_default();
    cfg->interim_results = true;
    cfg->endpointing_ms = 300;
    cfg->utterance_end_ms = 1000;
    cfg->vad_events = true;
    cfg->smart_format = true;
    cfg->punctuate = true;
    cfg->extra_query = "";
    cfg->connect_timeout_ms = 3000;
    cfg->write_timeout_ms = 200;
    cfg->keepalive_ms = 4000;
    cfg->finalize_timeout_ms = 2500;
    cfg->max_message = CPH_WS_MAX_MESSAGE_BYTES;
}

static bool printable(const char *s, size_t max)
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
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20u || c > 0x7Eu) {
            return false;
        }
    }
    return true;
}

cph_status_t cph_stt_stream_cfg_validate(const cph_stt_stream_cfg_t *c)
{
    if (c == NULL) {
        return CPH_ERR_ARG;
    }
    if (!printable(c->host, 128) || c->host[0] == '\0' || strchr(c->host, '/') != NULL || c->port == 0 ||
        !printable(c->path, 64) || c->path[0] != '/' || strchr(c->path, '?') != NULL || c->api_key == NULL ||
        (c->api_key[0] != '\0' && !printable(c->api_key, 400)) || !printable(c->auth_scheme, 32) ||
        c->auth_scheme[0] == '\0' || !printable(c->model, 64) || c->model[0] == '\0' || c->language == NULL ||
        (c->language[0] != '\0' && !printable(c->language, 32)) || c->extra_query == NULL ||
        (c->extra_query[0] != '\0' && !printable(c->extra_query, 200)) || strchr(c->extra_query, '#') != NULL ||
        cph_pcm_frame_bytes(c->format) == 0 || c->format.bits != 16 || c->endpointing_ms < -1 ||
        c->endpointing_ms > 60000 || c->utterance_end_ms > 60000 || c->connect_timeout_ms < 100 ||
        c->connect_timeout_ms > 60000 || c->write_timeout_ms == 0 || c->write_timeout_ms > 10000 ||
        c->keepalive_ms < 500 || c->finalize_timeout_ms < 100 || c->finalize_timeout_ms > 60000 ||
        c->max_message < 1024 || c->max_message > CPH_WS_MAX_MESSAGE_BYTES) {
        return CPH_ERR_CONFIG;
    }
    if (!c->tls && c->api_key[0] != '\0' && !c->allow_insecure) {
        return CPH_ERR_CONFIG; /* never send the key in clear text unless explicitly allowed */
    }
    return CPH_OK;
}

static bool qp(char *p, size_t cap, size_t *len, const char *name, const char *val)
{
    size_t nl = strlen(name);
    if (*len + nl + 2 >= cap) {
        return false;
    }
    p[(*len)++] = '&';
    memcpy(p + *len, name, nl);
    *len += nl;
    p[(*len)++] = '=';
    p[*len] = '\0';
    return cph_url_append_encoded(p, cap, len, val);
}

static bool qp_u(char *p, size_t cap, size_t *len, const char *name, uint32_t v)
{
    char num[12];
    cph_sbuf_t b;
    cph_sbuf_init(&b, num, sizeof(num));
    cph_sbuf_put_uint(&b, v);
    (void)cph_sbuf_finish(&b);
    return qp(p, cap, len, name, num);
}

cph_status_t cph_stt_stream_build_path(const cph_stt_stream_cfg_t *c, char *path, size_t cap)
{
    size_t len;
    bool ok;
    if (cph_stt_stream_cfg_validate(c) != CPH_OK) {
        return CPH_ERR_CONFIG;
    }
    len = strlen(c->path);
    if (len + 8 >= cap) {
        return CPH_ERR_NO_SPACE;
    }
    memcpy(path, c->path, len);
    memcpy(path + len, "?model=", 8);
    len += 7;
    ok = cph_url_append_encoded(path, cap, &len, c->model);
    if (ok && c->language[0] != '\0') {
        ok = qp(path, cap, &len, "language", c->language);
    }
    ok = ok && qp(path, cap, &len, "encoding", "linear16") && qp_u(path, cap, &len, "sample_rate", c->format.sample_rate) &&
         qp_u(path, cap, &len, "channels", c->format.channels) &&
         qp(path, cap, &len, "interim_results", c->interim_results ? "true" : "false");
    if (ok && c->endpointing_ms < 0) {
        ok = qp(path, cap, &len, "endpointing", "false");
    } else if (ok && c->endpointing_ms > 0) {
        ok = qp_u(path, cap, &len, "endpointing", (uint32_t)c->endpointing_ms);
    }
    if (ok && c->utterance_end_ms > 0) {
        ok = qp_u(path, cap, &len, "utterance_end_ms", c->utterance_end_ms);
    }
    ok = ok && qp(path, cap, &len, "vad_events", c->vad_events ? "true" : "false") &&
         qp(path, cap, &len, "smart_format", c->smart_format ? "true" : "false") &&
         qp(path, cap, &len, "punctuate", c->punctuate ? "true" : "false");
    if (ok && c->extra_query[0] != '\0') {
        size_t el = strlen(c->extra_query);
        ok = len + el + 2 < cap;
        if (ok) {
            path[len++] = '&';
            memcpy(path + len, c->extra_query, el + 1);
        }
    }
    return ok ? CPH_OK : CPH_ERR_NO_SPACE;
}

/* ---- message parser ---- */

static uint32_t sec_to_ms(const cJSON *n)
{
    if (!cJSON_IsNumber(n) || !(n->valuedouble >= 0.0) || n->valuedouble > 86400.0) {
        return 0;
    }
    return (uint32_t)(n->valuedouble * 1000.0 + 0.5);
}

bool cph_deepgram_live_parse(const char *json, size_t len, cph_stt_event_t *ev)
{
    bool tc, ok = false, clipped;
    cJSON *root;
    const char *type;
    memset(ev, 0, sizeof(*ev));
    ev->type = CPH_SE_OTHER;
    /* Results messages carry word timings: allow up to CPH_LIVE_JSON_MAX_VALUES values (a message is at most
     * CPH_WS_MAX_MESSAGE_BYTES, i.e. < 8192 values); DOM bound ~ 8192 x sizeof(cJSON) */
    tc = !cph_json_within_limits(json, len, 12, CPH_LIVE_JSON_MAX_VALUES);
    root = tc ? NULL : cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        if (len > 20 && memchr(json, '{', len) != NULL && strstr(json, "\"Results\"") != NULL) {
            /* a Results message we cannot read: never silently lose final words */
            ev->type = CPH_SE_ERROR;
            memcpy(ev->text, "unreadable Results message", 26);
            ev->text_len = 26;
            ev->text[26] = '\0';
            return true;
        }
        return false;
    }
    type = cph_json_get_str(root, "type");
    if (type == NULL) {
        cJSON_Delete(root);
        return false;
    }
    if (strcmp(type, "Results") == 0) {
        const cJSON *ch = cJSON_GetObjectItemCaseSensitive(root, "channel");
        const cJSON *alt = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(ch, "alternatives"), 0);
        const cJSON *tr = cJSON_GetObjectItemCaseSensitive(alt, "transcript");
        const cJSON *fin = cJSON_GetObjectItemCaseSensitive(root, "is_final");
        if (cJSON_IsObject(ch) && (alt == NULL || cJSON_IsObject(alt)) && (tr == NULL || cJSON_IsString(tr)) &&
            (fin == NULL || cJSON_IsBool(fin))) {
            ok = true;
            if (cJSON_IsString(tr)) {
                ok = cph_clean_transcript(tr->valuestring, ev->text, sizeof(ev->text), &ev->text_len, &clipped);
            }
            ev->type = cJSON_IsTrue(fin) ? CPH_SE_FINAL : CPH_SE_INTERIM;
            ev->speech_final = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "speech_final"));
            ev->from_finalize = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "from_finalize"));
            ev->start_ms = sec_to_ms(cJSON_GetObjectItemCaseSensitive(root, "start"));
            ev->duration_ms = sec_to_ms(cJSON_GetObjectItemCaseSensitive(root, "duration"));
        }
    } else if (strcmp(type, "UtteranceEnd") == 0) {
        ev->type = CPH_SE_UTTERANCE_END;
        ev->start_ms = sec_to_ms(cJSON_GetObjectItemCaseSensitive(root, "last_word_end"));
        ok = true;
    } else if (strcmp(type, "SpeechStarted") == 0) {
        ev->type = CPH_SE_SPEECH_STARTED;
        ev->start_ms = sec_to_ms(cJSON_GetObjectItemCaseSensitive(root, "timestamp"));
        ok = true;
    } else if (strcmp(type, "Metadata") == 0) {
        ev->type = CPH_SE_METADATA;
        ev->duration_ms = sec_to_ms(cJSON_GetObjectItemCaseSensitive(root, "duration"));
        ok = true;
    } else if (strcmp(type, "Error") == 0) {
        const char *d = cph_json_get_str(root, "description");
        if (d == NULL) {
            d = cph_json_get_str(root, "message");
        }
        ev->type = CPH_SE_ERROR;
        if (d != NULL) {
            (void)cph_clean_transcript(d, ev->text, 160, &ev->text_len, &clipped);
        }
        ok = true;
    } else {
        ok = true; /* unknown type: ignored */
    }
    cJSON_Delete(root);
    if (!ok) {
        memset(ev, 0, sizeof(*ev));
    }
    return ok;
}

/* ---- session ---- */

static uint32_t now_ms(const cph_stt_stream_t *s)
{
    return s->clock.now_ms(s->clock.ctx);
}

cph_ws_err_t cph_stt_stream_open(cph_stt_stream_t *s, const cph_stt_stream_cfg_t *cfg, cph_stream_t stream,
                                 cph_rng_t rng, cph_clock_t clock)
{
    cph_header_t h[1];
    size_t nh = 0;
    cph_ws_err_t e;
    cph_sbuf_t a;
    if (s == NULL || cfg == NULL || clock.now_ms == NULL) {
        return CPH_WS_BAD_ARG;
    }
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->clock = clock;
    if (cph_stt_stream_build_path(cfg, s->path, sizeof(s->path)) != CPH_OK) {
        s->last_err = CPH_WS_BAD_ARG;
        return CPH_WS_BAD_ARG;
    }
    if (cfg->api_key[0] != '\0') {
        cph_sbuf_init(&a, s->auth, sizeof(s->auth));
        cph_sbuf_put(&a, cfg->auth_scheme);
        cph_sbuf_putc(&a, ' ');
        cph_sbuf_put(&a, cfg->api_key);
        if (cph_sbuf_finish(&a) == 0) {
            cph_secure_zero(s->auth, sizeof(s->auth));
            s->last_err = CPH_WS_BAD_ARG;
            return CPH_WS_BAD_ARG;
        }
        h[0].name = "Authorization";
        h[0].value = s->auth;
        h[0].secret = true;
        nh = 1;
    }
    e = cph_ws_connect(&s->ws, stream, rng, clock, cfg->host, cfg->port, cfg->tls, s->path, h, nh, cfg->max_message,
                       cfg->connect_timeout_ms);
    cph_secure_zero(s->auth, sizeof(s->auth));
    s->last_err = e;
    if (e != CPH_WS_OK) {
        return e;
    }
    s->open = true;
    s->open_ms = s->ws.handshake_ms;
    s->last_send_ms = now_ms(s);
    return CPH_WS_OK;
}

static cph_ws_err_t send_text(cph_stt_stream_t *s, const char *json)
{
    cph_ws_err_t e = cph_ws_send(&s->ws, CPH_WS_OP_TEXT, (const uint8_t *)json, strlen(json), s->cfg.write_timeout_ms);
    if (e != CPH_WS_OK) {
        s->open = false;
        s->last_err = e;
    } else {
        s->last_send_ms = now_ms(s);
    }
    return e;
}

cph_ws_err_t cph_stt_stream_feed(cph_stt_stream_t *s, const uint8_t *pcm, size_t len)
{
    size_t fb;
    if (s == NULL) {
        return CPH_WS_BAD_ARG;
    }
    fb = cph_pcm_frame_bytes(s->cfg.format);
    if ((pcm == NULL && len > 0) || fb == 0 || len % fb != 0) {
        return CPH_WS_BAD_ARG;
    }
    if (!s->open || s->finalize_sent) {
        return CPH_WS_CLOSED;
    }
    while (len > 0) {
        size_t n = len < 8192u ? len : 8192u;
        cph_ws_err_t e = cph_ws_send(&s->ws, CPH_WS_OP_BINARY, pcm, n, s->cfg.write_timeout_ms);
        if (e == CPH_WS_TIMEOUT) {
            s->last_err = e;
            return e; /* busy: this part was not sent, the session stays open */
        }
        if (e != CPH_WS_OK) {
            s->open = false;
            s->last_err = e;
            return e;
        }
        s->audio_bytes_sent += n;
        pcm += n;
        len -= n;
    }
    s->last_send_ms = now_ms(s);
    return CPH_WS_OK;
}

static void append_final(cph_stt_stream_t *s, const cph_stt_event_t *ev)
{
    size_t room, cut;
    if (ev->text_len == 0) {
        return;
    }
    if (s->final_len > 0 && s->final_len + 1 < sizeof(s->final_text)) {
        s->final_text[s->final_len++] = ' ';
    }
    room = sizeof(s->final_text) - 1 - s->final_len;
    cut = cph_utf8_clip(ev->text, ev->text_len, room, room);
    if (cut < ev->text_len) {
        s->final_clipped = true;
    }
    memcpy(s->final_text + s->final_len, ev->text, cut);
    s->final_len += cut;
    s->final_text[s->final_len] = '\0';
}

cph_ws_err_t cph_stt_stream_poll(cph_stt_stream_t *s, uint32_t timeout_ms, cph_stt_event_t *ev)
{
    cph_ws_message_t m;
    cph_ws_err_t e;
    if (s == NULL || ev == NULL) {
        return CPH_WS_BAD_ARG;
    }
    memset(ev, 0, sizeof(*ev));
    if (!s->open) {
        ev->type = CPH_SE_CLOSED;
        return CPH_WS_CLOSED;
    }
    if (!s->finalize_sent && now_ms(s) - s->last_send_ms >= s->cfg.keepalive_ms) {
        e = send_text(s, "{\"type\":\"KeepAlive\"}");
        if (e != CPH_WS_OK) {
            ev->type = CPH_SE_CLOSED;
            return e;
        }
        s->keepalives++;
    }
    e = cph_ws_recv(&s->ws, &m, timeout_ms);
    if (e == CPH_WS_TIMEOUT) {
        return e;
    }
    if (e != CPH_WS_OK) {
        s->open = false;
        s->last_err = e;
        s->close_code = s->ws.close_code;
        ev->type = CPH_SE_CLOSED;
        ev->at_ms = now_ms(s);
        return e;
    }
    if (m.type != CPH_WS_OP_TEXT || !cph_deepgram_live_parse((const char *)m.data, m.len, ev)) {
        ev->type = CPH_SE_OTHER;
    }
    ev->at_ms = now_ms(s);
    if (ev->type == CPH_SE_FINAL) {
        s->finals++;
        append_final(s, ev);
    } else if (ev->type == CPH_SE_INTERIM) {
        s->interims++;
    }
    return CPH_WS_OK;
}

cph_ws_err_t cph_stt_stream_finish(cph_stt_stream_t *s, void (*on_event)(void *user, const cph_stt_event_t *ev),
                                   void *user)
{
    cph_stt_event_t *evp;
    uint32_t deadline;
    cph_ws_err_t e = CPH_WS_OK;
    bool server_error = false;
    if (s == NULL) {
        return CPH_WS_BAD_ARG;
    }
    evp = &s->finish_ev;
    if (!s->open) {
        return s->last_err == CPH_WS_OK ? CPH_WS_CLOSED : s->last_err;
    }
    deadline = now_ms(s) + s->cfg.finalize_timeout_ms;
    e = send_text(s, "{\"type\":\"Finalize\"}");
    if (e != CPH_WS_OK) {
        return e;
    }
    s->finalize_sent = true;
    for (;;) {
        int32_t left = (int32_t)(deadline - now_ms(s));
        if (left <= 0) {
            break;
        }
        e = cph_stt_stream_poll(s, (uint32_t)left, evp);
        if (e == CPH_WS_TIMEOUT) {
            break;
        }
        if (e != CPH_WS_OK) {
            if (on_event != NULL) {
                on_event(user, evp);
            }
            break;
        }
        if (on_event != NULL) {
            on_event(user, evp);
        }
        if (evp->type == CPH_SE_FINAL && evp->from_finalize) {
            s->finalize_confirmed = true;
            break;
        }
        if (evp->type == CPH_SE_METADATA) {
            break;
        }
        if (evp->type == CPH_SE_ERROR) {
            server_error = true;
            break;
        }
    }
    if (s->open) {
        if (send_text(s, "{\"type\":\"CloseStream\"}") == CPH_WS_OK) {
            /* give the server a moment for the remaining results / Metadata, then close */
            uint32_t d2 = now_ms(s) + 500u;
            for (;;) {
                int32_t left = (int32_t)(d2 - now_ms(s));
                if (left <= 0 || cph_stt_stream_poll(s, (uint32_t)left, evp) != CPH_WS_OK) {
                    break;
                }
                if (on_event != NULL) {
                    on_event(user, evp);
                }
                if (evp->type == CPH_SE_METADATA) {
                    break;
                }
            }
        }
        if (s->open) {
            (void)cph_ws_close(&s->ws, 1000, 500);
        }
        s->open = false;
    }
    if (server_error) {
        s->last_err = CPH_WS_PROTOCOL;
        return CPH_WS_PROTOCOL;
    }
    if (s->finalize_confirmed || s->finals > 0) {
        return CPH_WS_OK;
    }
    if (e == CPH_WS_OK || e == CPH_WS_TIMEOUT) {
        /* nothing came back: an empty utterance is only trusted if no audio was sent */
        return s->audio_bytes_sent == 0 ? CPH_WS_OK : CPH_WS_TIMEOUT;
    }
    return e;
}

void cph_stt_stream_abort(cph_stt_stream_t *s)
{
    if (s != NULL) {
        cph_ws_abort(&s->ws);
        s->open = false;
    }
}
