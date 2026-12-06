/*
 * TTS chain + ElevenLabs streaming adapter.
 *
 * ElevenLabs facts (source: official Python SDK elevenlabs 2.79.0 from PyPI, Fern-generated:
 * text_to_speech/raw_client.py `stream`, core/client_wrapper.py, environment.py,
 * text_to_speech/types/text_to_speech_stream_request_output_format.py, types/voice_settings.py,
 * types/http_validation_error.py):
 *   POST https://api.elevenlabs.io/v1/text-to-speech/{voice_id}/stream, header xi-api-key: <key>,
 *   content-type application/json; query output_format (enum incl. "pcm_16000"),
 *   optimize_streaming_latency (0..4); JSON body text, model_id, language_code (ISO 639-1, "not
 *   supported for multilingual_v2 models"), voice_settings {stability, similarity_boost, style,
 *   use_speaker_boost, speed}; the response body is the audio byte stream; 422 body
 *   {"detail":[{"loc":[...],"msg":"...","type":"..."}]}. Model ids "eleven_flash_v2_5" and
 *   "eleven_multilingual_v2" appear in the SDK.
 * [НЕ ПРОВЕРЕНО]: byte order / channel count of pcm_16000 (assumed signed 16-bit little-endian mono),
 * the error body of non-422 statuses (assumed {"detail":{"status","message"}}), Russian quality.
 */
#include <string.h>

#include "cph_internal.h"
#include "cph_tts.h"
#include "cph_utf8.h"

void cph_tts_cfg_defaults(cph_tts_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->name = "elevenlabs";
    cfg->base_url = "https://api.elevenlabs.io";
    cfg->api_key = "";
    cfg->auth_header = "xi-api-key";
    cfg->voice_id = "";
    cfg->models[0] = "eleven_flash_v2_5";
    cfg->models[1] = "eleven_multilingual_v2";
    cfg->model_count = 2;
    cfg->output_format = "pcm_16000";
    cfg->format = cph_pcm_default();
    cfg->language_code = "ru";
    cfg->language_code_skip = "multilingual_v2";
    cfg->stability_pct = -1;
    cfg->similarity_pct = -1;
    cfg->style_pct = -1;
    cfg->speed_pct = -1;
    cfg->use_speaker_boost = -1;
    cfg->optimize_streaming_latency = -1;
    cfg->extra_query = "";
    cfg->extra_body_json = NULL;
    cfg->timeout_ms = 15000;
    cfg->max_attempts = 1;
    cfg->max_text_bytes = 1000;
    cfg->send_previous_text = true;
}

void cph_tts_speechify_cfg_defaults(cph_tts_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->name = "speechify";
    cfg->base_url = "https://api.speechify.ai";
    cfg->api_key = "";
    cfg->auth_header = "Authorization";
    cfg->voice_id = "";
    cfg->models[0] = "simba-3.5";
    cfg->model_count = 1;
    cfg->output_format = "pcm_16000";
    cfg->format = cph_pcm_default();
    cfg->language_code = "ru-RU";
    cfg->language_code_skip = NULL;
    cfg->stability_pct = -1;
    cfg->similarity_pct = -1;
    cfg->style_pct = -1;
    cfg->speed_pct = -1;
    cfg->use_speaker_boost = -1;
    cfg->optimize_streaming_latency = -1;
    cfg->extra_query = "";
    cfg->extra_body_json = NULL;
    cfg->timeout_ms = 15000;
    cfg->max_attempts = 1;
    cfg->max_text_bytes = 1000;
    cfg->send_previous_text = false;
}

const cph_tts_adapter_t *cph_tts_adapter_find(const char *id)
{
    if (id == NULL) {
        return NULL;
    }
    if (strcmp(id, cph_tts_elevenlabs.id) == 0) {
        return &cph_tts_elevenlabs;
    }
    if (strcmp(id, cph_tts_speechify.id) == 0) {
        return &cph_tts_speechify;
    }
    return NULL;
}

/* ---- ElevenLabs adapter ---- */

static bool add_pct(cJSON *vs, const char *key, int16_t pct)
{
    if (pct < 0) {
        return true;
    }
    return cJSON_AddNumberToObject(vs, key, (double)pct / 100.0) != NULL;
}

static cph_status_t el_build(const cph_tts_cfg_t *cfg, size_t model_index, const char *text, cph_request_t *req)
{
    size_t len;
    cJSON *root, *vs;
    cph_status_t st;
    bool ok;
    const char *model = cfg->models[model_index];
    req->header_count = 0;
    req->body_len = 0;
    if (!cph_build_url(req->url, req->url_cap, cfg->base_url, "/v1/text-to-speech/")) {
        return CPH_ERR_NO_SPACE;
    }
    len = strlen(req->url);
    if (!cph_url_append_encoded(req->url, req->url_cap, &len, cfg->voice_id) || len + 30 >= req->url_cap) {
        return CPH_ERR_NO_SPACE;
    }
    memcpy(req->url + len, "/stream?output_format=", 23);
    len += 22;
    if (!cph_url_append_encoded(req->url, req->url_cap, &len, cfg->output_format)) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->optimize_streaming_latency >= 0) {
        if (len + 32 >= req->url_cap) {
            return CPH_ERR_NO_SPACE;
        }
        memcpy(req->url + len, "&optimize_streaming_latency=", 29);
        len += 28;
        req->url[len++] = (char)('0' + cfg->optimize_streaming_latency);
        req->url[len] = '\0';
    }
    if (cfg->extra_query[0] != '\0') {
        size_t el = strlen(cfg->extra_query);
        if (len + el + 2 >= req->url_cap) {
            return CPH_ERR_NO_SPACE;
        }
        req->url[len++] = '&';
        memcpy(req->url + len, cfg->extra_query, el + 1);
    }
    if (!cph_req_add_header(req, "Content-Type", "application/json", false)) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->api_key[0] != '\0') {
        size_t kl = strlen(cfg->api_key);
        if (kl >= req->auth_cap) {
            return CPH_ERR_NO_SPACE;
        }
        memcpy(req->auth_value, cfg->api_key, kl + 1);
        if (!cph_req_add_header(req, cfg->auth_header, req->auth_value, true)) {
            return CPH_ERR_NO_SPACE;
        }
    }
    root = cJSON_CreateObject();
    if (root == NULL) {
        return CPH_ERR_JSON;
    }
    ok = cJSON_AddItemToObjectCS(root, "text", cJSON_CreateStringReference(text)) &&
         cJSON_AddItemToObjectCS(root, "model_id", cJSON_CreateStringReference(model));
    if (ok && cfg->language_code[0] != '\0' &&
        (cfg->language_code_skip == NULL || cfg->language_code_skip[0] == '\0' || strstr(model, cfg->language_code_skip) == NULL)) {
        ok = cJSON_AddItemToObjectCS(root, "language_code", cJSON_CreateStringReference(cfg->language_code));
    }
    if (ok && cfg->send_previous_text && req->previous_text != NULL && req->previous_text[0] != '\0') {
        ok = cJSON_AddItemToObjectCS(root, "previous_text", cJSON_CreateStringReference(req->previous_text));
    }
    if (ok && (cfg->stability_pct >= 0 || cfg->similarity_pct >= 0 || cfg->style_pct >= 0 || cfg->speed_pct >= 0 ||
               cfg->use_speaker_boost >= 0)) {
        vs = cJSON_AddObjectToObject(root, "voice_settings");
        ok = vs != NULL && add_pct(vs, "stability", cfg->stability_pct) &&
             add_pct(vs, "similarity_boost", cfg->similarity_pct) && add_pct(vs, "style", cfg->style_pct) &&
             add_pct(vs, "speed", cfg->speed_pct);
        if (ok && cfg->use_speaker_boost >= 0) {
            ok = cJSON_AddItemToObjectCS(vs, "use_speaker_boost", cJSON_CreateBool(cfg->use_speaker_boost > 0));
        }
    }
    if (ok && !cph_merge_extra_body(root, cfg->extra_body_json)) {
        cJSON_Delete(root);
        return CPH_ERR_CONFIG;
    }
    if (!ok) {
        cJSON_Delete(root);
        return CPH_ERR_JSON;
    }
    st = cph_req_print_body(req, root);
    cJSON_Delete(root);
    return st;
}

static void el_error(const cph_tts_cfg_t *cfg, int status, const char *body, size_t len, cph_outcome_t *outcome,
                     char *etype, size_t tcap, char *emsg, size_t mcap)
{
    bool tc;
    cJSON *root;
    const cJSON *d;
    const char *type = NULL, *msg = NULL;
    *outcome = cph_classify_http_status(status);
    etype[0] = '\0';
    emsg[0] = '\0';
    root = cph_json_parse_limited(body, len, &tc);
    d = cJSON_GetObjectItemCaseSensitive(root, "detail");
    if (cJSON_IsArray(d)) {
        const cJSON *e0 = cJSON_GetArrayItem(d, 0);
        type = cph_json_get_str(e0, "type");
        msg = cph_json_get_str(e0, "msg");
    } else if (cJSON_IsObject(d)) {
        type = cph_json_get_str(d, "status");
        if (type == NULL) {
            type = cph_json_get_str(d, "code");
        }
        msg = cph_json_get_str(d, "message");
    } else if (cJSON_IsString(d)) {
        msg = d->valuestring;
    }
    if (type != NULL) {
        cph_copy_clipped(etype, tcap, type, strlen(type));
    }
    if (msg != NULL) {
        cph_copy_clipped(emsg, mcap, msg, strlen(msg));
    }
    cJSON_Delete(root);
    cph_redact_secret(etype, cfg->api_key);
    cph_redact_secret(emsg, cfg->api_key);
}

const cph_tts_adapter_t cph_tts_elevenlabs = {"elevenlabs", el_build, el_error};

/* ---- Speechify adapter (POST {base_url}/v1/audio/stream) ---- */

static cph_status_t sp_build(const cph_tts_cfg_t *cfg, size_t model_index, const char *text, cph_request_t *req)
{
    size_t len;
    cJSON *root;
    cph_status_t st;
    bool ok;
    const char *model = cfg->models[model_index];
    req->header_count = 0;
    req->body_len = 0;
    if (!cph_build_url(req->url, req->url_cap, cfg->base_url, "/v1/audio/stream")) {
        return CPH_ERR_NO_SPACE;
    }
    len = strlen(req->url);
    if (cfg->extra_query[0] != '\0') {
        size_t el = strlen(cfg->extra_query);
        if (len + el + 2 >= req->url_cap) {
            return CPH_ERR_NO_SPACE;
        }
        req->url[len++] = '?';
        memcpy(req->url + len, cfg->extra_query, el + 1);
    }
    if (!cph_req_add_header(req, "Content-Type", "application/json", false)) {
        return CPH_ERR_NO_SPACE;
    }
    if (cfg->api_key[0] != '\0') {
        size_t kl = strlen(cfg->api_key);
        if (7u + kl >= req->auth_cap) {
            return CPH_ERR_NO_SPACE;
        }
        memcpy(req->auth_value, "Bearer ", 7u);
        memcpy(req->auth_value + 7u, cfg->api_key, kl + 1u);
        if (!cph_req_add_header(req, cfg->auth_header, req->auth_value, true)) {
            return CPH_ERR_NO_SPACE;
        }
    }
    root = cJSON_CreateObject();
    if (root == NULL) {
        return CPH_ERR_JSON;
    }
    ok = cJSON_AddItemToObjectCS(root, "input", cJSON_CreateStringReference(text)) &&
         cJSON_AddItemToObjectCS(root, "voice_id", cJSON_CreateStringReference(cfg->voice_id)) &&
         cJSON_AddItemToObjectCS(root, "model", cJSON_CreateStringReference(model));
    if (ok && cfg->output_format[0] != '\0') {
        ok = cJSON_AddItemToObjectCS(root, "output_format", cJSON_CreateStringReference(cfg->output_format));
    }
    if (ok && cfg->language_code[0] != '\0' &&
        (cfg->language_code_skip == NULL || cfg->language_code_skip[0] == '\0' ||
         strstr(model, cfg->language_code_skip) == NULL)) {
        ok = cJSON_AddItemToObjectCS(root, "language", cJSON_CreateStringReference(cfg->language_code));
    }
    if (ok && !cph_merge_extra_body(root, cfg->extra_body_json)) {
        cJSON_Delete(root);
        return CPH_ERR_CONFIG;
    }
    if (!ok) {
        cJSON_Delete(root);
        return CPH_ERR_JSON;
    }
    st = cph_req_print_body(req, root);
    cJSON_Delete(root);
    return st;
}

static void sp_error(const cph_tts_cfg_t *cfg, int status, const char *body, size_t len, cph_outcome_t *outcome,
                     char *etype, size_t tcap, char *emsg, size_t mcap)
{
    bool tc;
    cJSON *root;
    const cJSON *err_obj;
    const char *type = NULL, *msg = NULL;
    *outcome = cph_classify_http_status(status);
    etype[0] = '\0';
    emsg[0] = '\0';
    root = cph_json_parse_limited(body, len, &tc);
    err_obj = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (cJSON_IsObject(err_obj)) {
        type = cph_json_get_str(err_obj, "type");
        if (type == NULL) {
            type = cph_json_get_str(err_obj, "code");
        }
        msg = cph_json_get_str(err_obj, "message");
    } else {
        type = cph_json_get_str(root, "code");
        if (type == NULL) {
            type = cph_json_get_str(root, "type");
        }
        msg = cph_json_get_str(root, "message");
    }
    if (type != NULL) {
        cph_copy_clipped(etype, tcap, type, strlen(type));
    }
    if (msg != NULL) {
        cph_copy_clipped(emsg, mcap, msg, strlen(msg));
    }
    cJSON_Delete(root);
    cph_redact_secret(etype, cfg->api_key);
    cph_redact_secret(emsg, cfg->api_key);
}

const cph_tts_adapter_t cph_tts_speechify = {"speechify", sp_build, sp_error};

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

static bool pct_ok(int16_t v, int16_t max)
{
    return v == -1 || (v >= 0 && v <= max);
}

cph_status_t cph_tts_init(cph_tts_t *t, const cph_tts_adapter_t *adapter, const cph_tts_cfg_t *cfg,
                          cph_transport_t transport, cph_clock_t clock, uint32_t deadline_ms)
{
    size_t i;
    if (t == NULL || cfg == NULL || cfg->magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    memset(t, 0, sizeof(*t));
    if (adapter == NULL || transport.post == NULL || clock.now_ms == NULL || cfg->name == NULL || cfg->name[0] == '\0' ||
        !printable(cfg->base_url, 200, false) ||
        !(strncmp(cfg->base_url, "https://", 8) == 0 || (cfg->allow_http && strncmp(cfg->base_url, "http://", 7) == 0)) ||
        !printable(cfg->api_key, 400, false) || !printable(cfg->auth_header, 64, false) || cfg->auth_header[0] == '\0' ||
        strchr(cfg->auth_header, ':') != NULL || !printable(cfg->voice_id, 64, false) || cfg->voice_id[0] == '\0' ||
        cfg->model_count == 0 || cfg->model_count > CPH_SPEECH_MAX_MODELS || !printable(cfg->output_format, 32, false) ||
        cfg->output_format[0] == '\0' || cph_pcm_frame_bytes(cfg->format) == 0 ||
        cph_pcm_frame_bytes(cfg->format) > sizeof(t->carry) || cfg->language_code == NULL ||
        !printable(cfg->language_code, 16, false) || cfg->extra_query == NULL || !printable(cfg->extra_query, 200, false) ||
        strchr(cfg->extra_query, '#') != NULL || !pct_ok(cfg->stability_pct, 100) || !pct_ok(cfg->similarity_pct, 100) ||
        !pct_ok(cfg->style_pct, 100) || !pct_ok(cfg->speed_pct, 400) || cfg->use_speaker_boost < -1 ||
        cfg->use_speaker_boost > 1 || cfg->optimize_streaming_latency < -1 || cfg->optimize_streaming_latency > 4 ||
        cfg->timeout_ms < 100 || cfg->timeout_ms > 300000 || cfg->max_attempts < 1 || cfg->max_attempts > 4 ||
        cfg->max_text_bytes == 0 || cfg->max_text_bytes > CPH_TTS_TEXT_MAX_BYTES || deadline_ms < 500 ||
        deadline_ms > 600000) {
        return CPH_ERR_CONFIG;
    }
    for (i = 0; i < cfg->model_count; i++) {
        if (cfg->models[i] == NULL || cfg->models[i][0] == '\0' || !printable(cfg->models[i], 64, false)) {
            return CPH_ERR_CONFIG;
        }
    }
    if (cfg->extra_body_json != NULL && cfg->extra_body_json[0] != '\0') {
        bool tc;
        cJSON *x = cph_json_parse_limited(cfg->extra_body_json, strlen(cfg->extra_body_json), &tc);
        bool obj = cJSON_IsObject(x) != 0;
        cJSON_Delete(x);
        if (!obj) {
            return CPH_ERR_CONFIG;
        }
    }
    t->adapter = adapter;
    t->cfg = *cfg;
    t->transport = transport;
    t->clock = clock;
    t->deadline_ms = deadline_ms;
    t->first_byte_deadline_ms = 4000;
    t->req.url = t->url;
    t->req.url_cap = sizeof(t->url);
    t->req.auth_value = t->auth;
    t->req.auth_cap = sizeof(t->auth);
    t->req.body = t->body;
    t->req.body_cap = sizeof(t->body);
    t->initialised = true;
    return CPH_OK;
}

void cph_tts_wipe_secrets(cph_tts_t *t)
{
    if (t != NULL) {
        cph_secure_zero(t->auth, sizeof(t->auth));
    }
}

static cph_status_t check_text(cph_tts_t *t, const char *text, size_t len)
{
    if (text == NULL || len == 0 || len > t->cfg.max_text_bytes || !cph_utf8_valid(text, len, NULL)) {
        return CPH_ERR_INPUT;
    }
    memcpy(t->text, text, len);
    t->text[len] = '\0';
    return CPH_OK;
}

cph_status_t cph_tts_build_request(cph_tts_t *t, size_t index, const char *text, size_t len, const cph_request_t **out)
{
    cph_status_t st;
    if (t == NULL || !t->initialised || index >= t->cfg.model_count || out == NULL) {
        return CPH_ERR_ARG;
    }
    st = check_text(t, text, len);
    if (st != CPH_OK) {
        return st;
    }
    st = t->adapter->build_request(&t->cfg, index, t->text, &t->req);
    if (st != CPH_OK) {
        cph_tts_wipe_secrets(t);
        return st;
    }
    *out = &t->req;
    return CPH_OK;
}

static bool sink_write(cph_tts_t *t, const uint8_t *p, size_t n)
{
    if (n == 0) {
        return true;
    }
    if (t->res->audio_bytes == 0) {
        t->res->first_audio_at = t->clock.now_ms(t->clock.ctx);
        t->res->ttfb_ms = t->res->first_audio_at - t->t_start;
        if (t->res->first_audio_at == 0) {
            t->res->first_audio_at = 1; /* 0 means "none" */
        }
    }
    {
        /* honours the sink's space()/wait() (TCP back-pressure while we wait) until the end of this
         * request's budget / the turn cap; anything the sink cannot take in time is dropped -> partial */
        uint32_t dl = t->t_start + t->deadline_ms;
        size_t done = 0;
        cph_sink_result_t r;
        if (t->abs_deadline_at != 0 && (int32_t)(t->abs_deadline_at - dl) < 0) {
            dl = t->abs_deadline_at;
        }
        r = cph_sink_put(t->sink, p, n, cph_pcm_frame_bytes(t->cfg.format), t->clock, dl, &done);
        t->res->audio_bytes += done;
        if (r != CPH_SINK_OK) {
            t->sink_failed = true;
            return false;
        }
    }
    return true;
}

/* Re-assembles whole sample frames from arbitrary network chunks. */
static bool on_chunk(void *user, const char *data, size_t len)
{
    cph_tts_t *t = (cph_tts_t *)user;
    size_t fb = cph_pcm_frame_bytes(t->cfg.format);
    const uint8_t *p = (const uint8_t *)data;
    if (t->carry_len > 0) {
        size_t need = fb - t->carry_len;
        size_t take = len < need ? len : need;
        memcpy(t->carry + t->carry_len, p, take);
        t->carry_len += take;
        p += take;
        len -= take;
        if (t->carry_len < fb) {
            return true;
        }
        if (!sink_write(t, t->carry, fb)) {
            return false;
        }
        t->carry_len = 0;
    }
    {
        size_t whole = len - len % fb;
        if (!sink_write(t, p, whole)) {
            return false;
        }
        memcpy(t->carry, p + whole, len - whole);
        t->carry_len = len - whole;
    }
    return true;
}

static bool tts_retry_same(cph_outcome_t o)
{
    return o == CPH_OUT_NETWORK || o == CPH_OUT_HTTP_SERVER;
}

cph_status_t cph_tts_speak(cph_tts_t *t, const char *text, size_t len, const cph_audio_sink_t *sink, cph_tts_result_t *out)
{
    size_t m;
    if (t == NULL || !t->initialised || !cph_audio_sink_valid(sink) || out == NULL) {
        return CPH_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->outcome = CPH_OUT_SKIPPED_DEADLINE;
    out->model_index = -1;
    out->model = "";
    if (check_text(t, text, len) != CPH_OK) {
        return CPH_ERR_INPUT;
    }
    t->sink = sink;
    t->res = out;
    t->sink_failed = false;
    t->carry_len = 0;
    t->t_start = t->clock.now_ms(t->clock.ctx);
    for (m = 0; m < t->cfg.model_count; m++) {
        uint8_t n;
        for (n = 0; n < t->cfg.max_attempts; n++) {
            uint32_t elapsed = t->clock.now_ms(t->clock.ctx) - t->t_start;
            uint32_t remaining = elapsed < t->deadline_ms ? t->deadline_ms - elapsed : 0;
            if (t->abs_deadline_at != 0) {
                /* the turn's absolute cap (review 3 #2) bounds every TTS request */
                int32_t al = (int32_t)(t->abs_deadline_at - t->clock.now_ms(t->clock.ctx));
                uint32_t a_left = al > 0 ? (uint32_t)al : 0u;
                if (a_left < remaining) {
                    remaining = a_left;
                }
            }
            cph_http_request_t rq;
            cph_http_response_t rs;
            cph_speech_attempt_t *a;
            cph_outcome_t o;
            cph_transport_err_t te;
            uint32_t t0;
            if (out->attempt_count >= CPH_SPEECH_MAX_ATTEMPTS || remaining < 300 ||
                (out->attempt_count > 0 && elapsed > t->first_byte_deadline_ms)) {
                if (out->attempt_count < CPH_SPEECH_MAX_ATTEMPTS) {
                    a = &out->attempts[out->attempt_count++];
                    memset(a, 0, sizeof(*a));
                    a->model_index = (uint8_t)m;
                    a->outcome = CPH_OUT_SKIPPED_DEADLINE;
                }
                out->total_ms = t->clock.now_ms(t->clock.ctx) - t->t_start;
                return CPH_OK;
            }
            a = &out->attempts[out->attempt_count++];
            memset(a, 0, sizeof(*a));
            a->model_index = (uint8_t)m;
            t0 = t->clock.now_ms(t->clock.ctx);
            if (t->adapter->build_request(&t->cfg, m, t->text, &t->req) != CPH_OK) {
                cph_tts_wipe_secrets(t);
                o = CPH_OUT_BUILD_ERROR;
            } else {
                cph_http_request_init(&rq);
                cph_http_response_init(&rs, NULL, 0);
                rq.url = t->req.url;
                rq.headers = t->req.headers;
                rq.header_count = t->req.header_count;
                rq.body = t->req.body;
                rq.body_len = t->req.body_len;
                rq.timeout_ms = t->cfg.timeout_ms < remaining ? t->cfg.timeout_ms : remaining;
                rq.abs_deadline_at = t->abs_deadline_at;
                rs.body = t->err;
                rs.body_cap = sizeof(t->err);
                rs.on_chunk = on_chunk;
                rs.chunk_user = t;
                t->err[0] = '\0';
                t->carry_len = 0;
                te = t->transport.post(t->transport.ctx, &rq, &rs);
                cph_tts_wipe_secrets(t);
                a->http_status = rs.http_status;
                if (te == CPH_TR_ABORTED || t->sink_failed) {
                    o = CPH_OUT_BUILD_ERROR; /* sink refused audio: caller's decision, not the provider's */
                    cph_copy_clipped(out->error_message, sizeof(out->error_message), "sink stopped", 12);
                } else if (te == CPH_TR_TIMEOUT) {
                    o = CPH_OUT_TIMEOUT;
                } else if (te == CPH_TR_BAD_ARG) {
                    o = CPH_OUT_BUILD_ERROR;
                } else if (te != CPH_TR_OK) {
                    o = CPH_OUT_NETWORK;
                } else if (rs.http_status >= 200 && rs.http_status <= 299) {
                    o = CPH_OUT_OK;
                } else {
                    if (rs.body_len >= rs.body_cap) {
                        rs.body_len = rs.body_cap - 1;
                    }
                    t->err[rs.body_len] = '\0';
                    t->adapter->parse_error(&t->cfg, rs.http_status, t->err, rs.body_len, &o, a->error_type,
                                            sizeof(a->error_type), out->error_message, sizeof(out->error_message));
                }
            }
            a->outcome = o;
            a->latency_ms = t->clock.now_ms(t->clock.ctx) - t0;
            out->outcome = o;
            if (o == CPH_OUT_OK && out->audio_bytes == 0 && t->carry_len == 0) {
                out->outcome = o = CPH_OUT_PROTOCOL; /* 2xx without audio */
                a->outcome = o;
            }
            if (o == CPH_OUT_OK || out->audio_bytes > 0) {
                out->partial = o != CPH_OUT_OK;
                out->dropped_tail = t->carry_len != 0;
                out->model_index = (int)m;
                out->model = t->cfg.models[m];
                out->total_ms = t->clock.now_ms(t->clock.ctx) - t->t_start;
                return CPH_OK;
            }
            if (o == CPH_OUT_HTTP_AUTH || o == CPH_OUT_BUILD_ERROR) {
                out->total_ms = t->clock.now_ms(t->clock.ctx) - t->t_start;
                return CPH_OK;
            }
            if (!tts_retry_same(o)) {
                break;
            }
        }
    }
    out->total_ms = t->clock.now_ms(t->clock.ctx) - t->t_start;
    return CPH_OK;
}

cph_status_t cph_tts_speak_ctx(cph_tts_t *t, const char *text, size_t len, const char *previous_text,
                               const cph_audio_sink_t *sink, cph_tts_result_t *out)
{
    cph_status_t st;
    if (t == NULL) {
        return CPH_ERR_ARG;
    }
    if (previous_text != NULL && !cph_utf8_valid(previous_text, strlen(previous_text), NULL)) {
        previous_text = NULL;
    }
    t->req.previous_text = previous_text;
    st = cph_tts_speak(t, text, len, sink, out);
    t->req.previous_text = NULL;
    return st;
}

void cph_tts_set_deadline(cph_tts_t *t, uint32_t at)
{
    if (t != NULL) {
        t->abs_deadline_at = at;
    }
}
