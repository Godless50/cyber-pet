/*
 * STT chain + Deepgram pre-recorded adapter.
 *
 * Deepgram facts (source: official Python SDK deepgram-sdk 7.19.0 from PyPI, Fern-generated from the
 * Deepgram API definition, files listen/v1/media/raw_client.py, core/client_wrapper.py,
 * environment.py, types/listen_v1response*.py, types/error_response_*.py):
 *   POST https://api.deepgram.com/v1/listen, body = audio bytes, header content-type
 *   "application/octet-stream", Authorization: "Token <api key>"; query params model (enum includes
 *   "nova-3", "nova-2"), language (BCP-47), encoding (linear16, ...), smart_format, punctuate;
 *   response results.channels[].alternatives[].transcript / confidence, metadata.duration (s),
 *   metadata.request_id; error bodies {err_code, err_msg, request_id} or {category, message, details}.
 * [НЕ ПРОВЕРЕНО]: Russian support of each model (language=ru), REST parameters for raw PCM
 * (sample_rate / channels are SDK parameters of the live endpoint only), HTTP status per error.
 */
#include <string.h>

#include "cph_internal.h"
#include "cph_stt.h"
#include "cph_utf8.h"

void cph_stt_cfg_defaults(cph_stt_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->name = "deepgram";
    cfg->base_url = "https://api.deepgram.com";
    cfg->api_key = "";
    cfg->auth_scheme = "Token";
    cfg->models[0] = "nova-3";
    cfg->models[1] = "nova-2";
    cfg->model_count = 2;
    cfg->language = "ru";
    cfg->format = cph_pcm_default();
    cfg->container = CPH_STT_CONTAINER_WAV;
    cfg->content_type = "application/octet-stream";
    cfg->smart_format = true;
    cfg->punctuate = true;
    cfg->extra_query = "";
    cfg->timeout_ms = 6000;
    cfg->max_attempts = 1;
}

const cph_stt_adapter_t *cph_stt_adapter_find(const char *id)
{
    if (id != NULL && strcmp(id, cph_stt_deepgram.id) == 0) {
        return &cph_stt_deepgram;
    }
    return NULL;
}

bool cph_url_append_encoded(char *dst, size_t cap, size_t *len, const char *v)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *v != '\0'; v++) {
        unsigned char c = (unsigned char)*v;
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                     c == '_' || c == '.' || c == '~';
        size_t need = plain ? 1u : 3u;
        if (*len + need >= cap) {
            return false;
        }
        if (plain) {
            dst[(*len)++] = (char)c;
        } else {
            dst[(*len)++] = '%';
            dst[(*len)++] = hex[c >> 4];
            dst[(*len)++] = hex[c & 15u];
        }
    }
    dst[*len] = '\0';
    return true;
}

bool cph_clean_transcript(const char *src, char *dst, size_t cap, size_t *out_len, bool *clipped)
{
    size_t len = strlen(src), cut, i, start = 0;
    *clipped = false;
    *out_len = 0;
    dst[0] = '\0';
    if (!cph_utf8_valid(src, len, NULL)) {
        return false;
    }
    while (start < len && (src[start] == ' ' || src[start] == '\t' || src[start] == '\n' || src[start] == '\r')) {
        start++;
    }
    cut = cph_utf8_clip(src + start, len - start, cap - 1, cap);
    if (cut < len - start) {
        *clipped = true;
    }
    memcpy(dst, src + start, cut);
    for (i = 0; i < cut; i++) {
        if ((unsigned char)dst[i] < 0x20u || dst[i] == 0x7F) {
            dst[i] = ' ';
        }
    }
    while (cut > 0 && dst[cut - 1] == ' ') {
        cut--;
    }
    dst[cut] = '\0';
    *out_len = cut;
    return true;
}

/* ---- Deepgram adapter ---- */

static bool put_param(char *url, size_t cap, size_t *len, const char *name, const char *value)
{
    size_t nl = strlen(name);
    if (*len + nl + 2 >= cap) {
        return false;
    }
    url[(*len)++] = '&';
    memcpy(url + *len, name, nl);
    *len += nl;
    url[(*len)++] = '=';
    url[*len] = '\0';
    return cph_url_append_encoded(url, cap, len, value);
}

static cph_status_t dg_build(const cph_stt_cfg_t *cfg, size_t model_index, cph_request_t *req)
{
    size_t len = 0;
    char num[16];
    cph_sbuf_t a;
    req->header_count = 0;
    if (!cph_build_url(req->url, req->url_cap, cfg->base_url, "/v1/listen?model=")) {
        return CPH_ERR_NO_SPACE;
    }
    len = strlen(req->url);
    if (!cph_url_append_encoded(req->url, req->url_cap, &len, cfg->models[model_index])) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->language != NULL && cfg->language[0] != '\0' && !put_param(req->url, req->url_cap, &len, "language", cfg->language)) {
        return CPH_ERR_NO_SPACE;
    }
    if (!put_param(req->url, req->url_cap, &len, "smart_format", cfg->smart_format ? "true" : "false") ||
        !put_param(req->url, req->url_cap, &len, "punctuate", cfg->punctuate ? "true" : "false")) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->container == CPH_STT_CONTAINER_RAW) {
        cph_sbuf_t nb;
        cph_sbuf_init(&nb, num, sizeof(num));
        cph_sbuf_put_uint(&nb, cfg->format.sample_rate);
        (void)cph_sbuf_finish(&nb);
        if (!put_param(req->url, req->url_cap, &len, "encoding", "linear16") ||
            !put_param(req->url, req->url_cap, &len, "sample_rate", num)) {
            return CPH_ERR_NO_SPACE;
        }
        cph_sbuf_init(&nb, num, sizeof(num));
        cph_sbuf_put_uint(&nb, cfg->format.channels);
        (void)cph_sbuf_finish(&nb);
        if (!put_param(req->url, req->url_cap, &len, "channels", num)) {
            return CPH_ERR_NO_SPACE;
        }
    }
    if (cfg->extra_query != NULL && cfg->extra_query[0] != '\0') {
        size_t el = strlen(cfg->extra_query);
        if (len + el + 2 >= req->url_cap) {
            return CPH_ERR_NO_SPACE;
        }
        req->url[len++] = '&';
        memcpy(req->url + len, cfg->extra_query, el + 1);
        len += el;
    }
    if (!cph_req_add_header(req, "Content-Type", cfg->content_type, false)) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->api_key[0] != '\0') {
        cph_sbuf_init(&a, req->auth_value, req->auth_cap);
        cph_sbuf_put(&a, cfg->auth_scheme);
        cph_sbuf_putc(&a, ' ');
        cph_sbuf_put(&a, cfg->api_key);
        if (cph_sbuf_finish(&a) == 0) {
            cph_secure_zero(req->auth_value, req->auth_cap);
            return CPH_ERR_NO_SPACE;
        }
        if (!cph_req_add_header(req, "Authorization", req->auth_value, true)) {
            return CPH_ERR_NO_SPACE;
        }
    }
    return CPH_OK;
}

static void dg_error(const cph_stt_cfg_t *cfg, const char *body, size_t len, cph_stt_parse_t *out)
{
    bool tc;
    cJSON *root = cph_json_parse_limited(body, len, &tc);
    const char *type = NULL, *msg = NULL;
    if (cJSON_IsObject(root)) {
        type = cph_json_get_str(root, "err_code");
        msg = cph_json_get_str(root, "err_msg");
        if (type == NULL) {
            type = cph_json_get_str(root, "category");
        }
        if (msg == NULL) {
            msg = cph_json_get_str(root, "message");
        }
        if (msg == NULL) {
            msg = cph_json_get_str(root, "details");
        }
    }
    if (type != NULL) {
        cph_copy_clipped(out->error_type, sizeof(out->error_type), type, strlen(type));
    }
    if (msg != NULL) {
        cph_copy_clipped(out->error_message, sizeof(out->error_message), msg, strlen(msg));
    }
    cJSON_Delete(root);
    cph_redact_secret(out->error_type, cfg->api_key);
    cph_redact_secret(out->error_message, cfg->api_key);
}

static void dg_parse(const cph_stt_cfg_t *cfg, int status, const char *body, size_t len, cph_stt_parse_t *out)
{
    cph_outcome_t cls = cph_classify_http_status(status);
    bool tc;
    cJSON *root;
    const cJSON *res, *ch, *alt, *meta, *tr, *conf;
    out->outcome = CPH_OUT_PROTOCOL;
    out->text_len = 0;
    out->text[0] = '\0';
    out->clipped = false;
    out->confidence_permille = 0;
    out->audio_ms = 0;
    out->error_type[0] = '\0';
    out->error_message[0] = '\0';
    if (cls != CPH_OUT_OK) {
        out->outcome = cls;
        dg_error(cfg, body, len, out);
        return;
    }
    root = cph_json_parse_limited(body, len, &tc);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    res = cJSON_GetObjectItemCaseSensitive(root, "results");
    ch = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(res, "channels"), 0);
    alt = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(ch, "alternatives"), 0);
    tr = cJSON_GetObjectItemCaseSensitive(alt, "transcript");
    meta = cJSON_GetObjectItemCaseSensitive(root, "metadata");
    if (cJSON_IsObject(meta)) {
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(meta, "duration");
        if (cJSON_IsNumber(d) && d->valuedouble > 0.0 && d->valuedouble < 86400.0) {
            out->audio_ms = (uint32_t)(d->valuedouble * 1000.0);
        }
    }
    if (!cJSON_IsObject(alt)) {
        /* no channel / alternative: a valid "nothing recognised" if the channel exists but is empty */
        out->outcome = (cJSON_IsObject(ch) && cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(ch, "alternatives")))
                           ? CPH_OUT_OK
                           : CPH_OUT_PROTOCOL;
        cJSON_Delete(root);
        return;
    }
    if (tr != NULL && !cJSON_IsString(tr) && !cJSON_IsNull(tr)) {
        cJSON_Delete(root);
        return;
    }
    if (cJSON_IsString(tr) && !cph_clean_transcript(tr->valuestring, out->text, out->text_cap, &out->text_len, &out->clipped)) {
        cJSON_Delete(root);
        return; /* invalid UTF-8 -> PROTOCOL */
    }
    conf = cJSON_GetObjectItemCaseSensitive(alt, "confidence");
    if (cJSON_IsNumber(conf) && conf->valuedouble >= 0.0 && conf->valuedouble <= 1.0) {
        out->confidence_permille = (uint16_t)(conf->valuedouble * 1000.0 + 0.5);
    }
    out->outcome = CPH_OUT_OK;
    cJSON_Delete(root);
}

const cph_stt_adapter_t cph_stt_deepgram = {"deepgram", dg_build, dg_parse};

/* ---- chain ---- */

static bool printable(const char *s, size_t max, bool allow_space)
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
        if (c < 0x20u || c > 0x7Eu || (!allow_space && c == ' ')) {
            return false;
        }
    }
    return true;
}

static bool url_ok(const char *u, bool allow_http)
{
    return printable(u, 200, false) &&
           (strncmp(u, "https://", 8) == 0 || (allow_http && strncmp(u, "http://", 7) == 0));
}

cph_status_t cph_stt_init(cph_stt_t *s, const cph_stt_adapter_t *adapter, const cph_stt_cfg_t *cfg,
                          cph_transport_t transport, cph_clock_t clock, uint32_t deadline_ms)
{
    size_t i;
    if (s == NULL || cfg == NULL || cfg->magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    memset(s, 0, sizeof(*s));
    if (adapter == NULL || transport.post == NULL || clock.now_ms == NULL || cfg->name == NULL ||
        cfg->name[0] == '\0' || !url_ok(cfg->base_url, cfg->allow_http) || !printable(cfg->api_key, 400, false) ||
        !printable(cfg->auth_scheme, 32, false) || cfg->auth_scheme[0] == '\0' || cfg->model_count == 0 ||
        cfg->model_count > CPH_SPEECH_MAX_MODELS || !printable(cfg->content_type, 100, true) ||
        cfg->content_type[0] == '\0' || cfg->language == NULL || !printable(cfg->language, 32, false) ||
        cfg->extra_query == NULL || !printable(cfg->extra_query, 200, false) || strchr(cfg->extra_query, '#') != NULL ||
        cph_pcm_frame_bytes(cfg->format) == 0 || cfg->timeout_ms < 100 || cfg->timeout_ms > 120000 ||
        cfg->max_attempts < 1 || cfg->max_attempts > 4 || (unsigned)cfg->container > 1u || deadline_ms < 500 ||
        deadline_ms > 300000) {
        return CPH_ERR_CONFIG;
    }
    for (i = 0; i < cfg->model_count; i++) {
        if (cfg->models[i] == NULL || cfg->models[i][0] == '\0' || !printable(cfg->models[i], 64, false)) {
            return CPH_ERR_CONFIG;
        }
    }
    s->adapter = adapter;
    s->cfg = *cfg;
    s->transport = transport;
    s->clock = clock;
    s->deadline_ms = deadline_ms;
    s->min_attempt_ms = 500;
    s->req.url = s->url;
    s->req.url_cap = sizeof(s->url);
    s->req.auth_value = s->auth;
    s->req.auth_cap = sizeof(s->auth);
    s->initialised = true;
    return CPH_OK;
}

void cph_stt_wipe_secrets(cph_stt_t *s)
{
    if (s != NULL) {
        cph_secure_zero(s->auth, sizeof(s->auth));
    }
}

cph_status_t cph_stt_build_request(cph_stt_t *s, size_t index, size_t audio_bytes, const cph_request_t **out)
{
    cph_status_t st;
    (void)audio_bytes;
    if (s == NULL || !s->initialised || index >= s->cfg.model_count || out == NULL) {
        return CPH_ERR_ARG;
    }
    st = s->adapter->build_request(&s->cfg, index, &s->req);
    if (st != CPH_OK) {
        cph_stt_wipe_secrets(s);
        return st;
    }
    *out = &s->req;
    return CPH_OK;
}

static size_t body_pull(void *user, char *buf, size_t cap)
{
    cph_stt_t *s = (cph_stt_t *)user;
    size_t n = 0;
    if (s->hdr_pos < s->hdr_len) {
        n = s->hdr_len - s->hdr_pos;
        if (n > cap) {
            n = cap;
        }
        memcpy(buf, s->wav_hdr + s->hdr_pos, n);
        s->hdr_pos += n;
        return n;
    }
    if (s->sent >= s->src->total_bytes) {
        return 0;
    }
    if (cap > s->src->total_bytes - s->sent) {
        cap = s->src->total_bytes - s->sent;
    }
    n = s->src->read(s->src->user, (uint8_t *)buf, cap);
    if (n > cap) {
        return 0;
    }
    s->sent += n;
    return n;
}

static bool stt_retry_same(cph_outcome_t o)
{
    return o == CPH_OUT_NETWORK || o == CPH_OUT_HTTP_SERVER || o == CPH_OUT_PROTOCOL;
}

static bool stt_stop_chain(cph_outcome_t o)
{
    return o == CPH_OUT_HTTP_AUTH || o == CPH_OUT_BUILD_ERROR;
}

cph_status_t cph_stt_transcribe(cph_stt_t *s, const cph_audio_source_t *audio, cph_stt_result_t *out)
{
    uint32_t start;
    size_t m;
    bool first_use = true;
    if (s == NULL || !s->initialised || audio == NULL || out == NULL || audio->read == NULL) {
        return CPH_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->outcome = CPH_OUT_SKIPPED_DEADLINE;
    out->model_index = -1;
    out->model = "";
    if (audio->total_bytes == 0 || audio->total_bytes > 60u * 60u * 32000u ||
        audio->total_bytes % cph_pcm_frame_bytes(s->cfg.format) != 0) {
        return CPH_ERR_INPUT;
    }
    start = s->clock.now_ms(s->clock.ctx);
    for (m = 0; m < s->cfg.model_count; m++) {
        uint8_t n;
        for (n = 0; n < s->cfg.max_attempts; n++) {
            uint32_t elapsed = s->clock.now_ms(s->clock.ctx) - start;
            uint32_t remaining = elapsed < s->deadline_ms ? s->deadline_ms - elapsed : 0;
            cph_http_request_t rq;
            cph_http_response_t rs;
            cph_stt_parse_t pr;
            cph_speech_attempt_t *a;
            cph_outcome_t o;
            cph_transport_err_t te;
            uint32_t t0;
            if (remaining < s->min_attempt_ms || out->attempt_count >= CPH_SPEECH_MAX_ATTEMPTS) {
                if (out->attempt_count < CPH_SPEECH_MAX_ATTEMPTS) {
                    a = &out->attempts[out->attempt_count++];
                    memset(a, 0, sizeof(*a));
                    a->model_index = (uint8_t)m;
                    a->outcome = CPH_OUT_SKIPPED_DEADLINE;
                }
                out->outcome = CPH_OUT_SKIPPED_DEADLINE;
                out->total_ms = s->clock.now_ms(s->clock.ctx) - start;
                return CPH_OK;
            }
            if (!first_use && (audio->rewind == NULL || !audio->rewind(audio->user))) {
                out->total_ms = s->clock.now_ms(s->clock.ctx) - start;
                return CPH_OK; /* cannot replay the audio: keep the last outcome */
            }
            first_use = false;
            a = &out->attempts[out->attempt_count++];
            memset(a, 0, sizeof(*a));
            a->model_index = (uint8_t)m;
            t0 = s->clock.now_ms(s->clock.ctx);
            cph_http_request_init(&rq);
            cph_http_response_init(&rs, NULL, 0);
            memset(&pr, 0, sizeof(pr));
            pr.text = s->text;
            pr.text_cap = sizeof(s->text);
            if (s->adapter->build_request(&s->cfg, m, &s->req) != CPH_OK) {
                cph_stt_wipe_secrets(s);
                o = CPH_OUT_BUILD_ERROR;
            } else {
                s->hdr_len = 0;
                s->hdr_pos = 0;
                s->sent = 0;
                s->src = audio;
                if (s->cfg.container == CPH_STT_CONTAINER_WAV) {
                    s->hdr_len = cph_wav_header(s->wav_hdr, s->cfg.format, (uint32_t)audio->total_bytes);
                }
                rq.url = s->req.url;
                rq.headers = s->req.headers;
                rq.header_count = s->req.header_count;
                rq.body = NULL;
                rq.body_len = s->hdr_len + audio->total_bytes;
                rq.body_read = body_pull;
                rq.body_user = s;
                rq.timeout_ms = s->cfg.timeout_ms < remaining ? s->cfg.timeout_ms : remaining;
                rs.body = s->resp;
                rs.body_cap = sizeof(s->resp);
                s->resp[0] = '\0';
                te = s->transport.post(s->transport.ctx, &rq, &rs);
                cph_stt_wipe_secrets(s);
                if (rs.body_len >= rs.body_cap) {
                    rs.body_len = rs.body_cap - 1;
                }
                s->resp[rs.body_len] = '\0';
                if (te == CPH_TR_TIMEOUT) {
                    o = CPH_OUT_TIMEOUT;
                } else if (te == CPH_TR_BAD_ARG) {
                    o = CPH_OUT_BUILD_ERROR;
                } else if (te != CPH_TR_OK) {
                    o = CPH_OUT_NETWORK;
                } else if (rs.http_status >= 200 && rs.http_status <= 299 && rs.truncated) {
                    o = CPH_OUT_RESP_OVERFLOW;
                } else {
                    s->adapter->parse_response(&s->cfg, rs.http_status, s->resp, rs.body_len, &pr);
                    o = pr.outcome;
                }
                a->http_status = rs.http_status;
            }
            a->outcome = o;
            a->latency_ms = s->clock.now_ms(s->clock.ctx) - t0;
            memcpy(a->error_type, pr.error_type, sizeof(a->error_type));
            out->outcome = o;
            if (o == CPH_OUT_OK) {
                memcpy(out->text, s->text, pr.text_len + 1);
                out->text_len = pr.text_len;
                out->clipped = pr.clipped;
                out->confidence_permille = pr.confidence_permille;
                out->audio_ms = pr.audio_ms;
                out->model_index = (int)m;
                out->model = s->cfg.models[m];
                out->total_ms = s->clock.now_ms(s->clock.ctx) - start;
                return CPH_OK;
            }
            if (stt_stop_chain(o)) {
                out->total_ms = s->clock.now_ms(s->clock.ctx) - start;
                return CPH_OK;
            }
            if (!stt_retry_same(o)) {
                break;
            }
        }
    }
    out->total_ms = s->clock.now_ms(s->clock.ctx) - start;
    return CPH_OK;
}
