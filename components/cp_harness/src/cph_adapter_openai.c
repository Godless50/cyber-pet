/*
 * OpenAI-compatible Chat Completions adapter (DeepSeek, OpenAI, Yandex OpenAI-compatible endpoint,
 * OpenRouter-like gateways, local servers).
 *
 * Request shape verified against the OpenAI API reference (POST /chat/completions: model, messages,
 * max_tokens (deprecated in favour of max_completion_tokens on OpenAI), response_format json_object /
 * json_schema {name, strict, schema}). Everything provider-specific is configuration:
 *   path (default "/chat/completions"), auth header name + prefix (default "Authorization: Bearer "),
 *   response_format mode (default json_object), max_tokens field name (default "max_tokens"),
 *   extra static headers and extra top-level body fields.
 * Response: choices[0].message.content (string), message.refusal, finish_reason
 * (stop / length / content_filter / tool_calls / function_call), usage.prompt_tokens /
 * completion_tokens / prompt_tokens_details.cached_tokens. DeepSeek's usage.prompt_cache_hit_tokens is
 * read if present [НЕ ПРОВЕРЕНО].
 */
#include <string.h>

#include "cph_internal.h"
#include "cph_provider.h"

static bool add_message(cJSON *msgs, const char *role, const char *content)
{
    cJSON *m = cJSON_CreateObject();
    if (m == NULL) {
        return false;
    }
    if (!cJSON_AddItemToArray(msgs, m)) {
        cJSON_Delete(m);
        return false;
    }
    return cJSON_AddItemToObjectCS(m, "role", cJSON_CreateStringReference(role)) &&
           cJSON_AddItemToObjectCS(m, "content", cJSON_CreateStringReference(content));
}

static cph_status_t oai_build(const cph_provider_cfg_t *cfg, const cph_prompt_parts_t *parts, const void *schema,
                              cph_request_t *req)
{
    const cph_openai_opts_t *o = &cfg->openai;
    cJSON *root, *msgs;
    cph_sbuf_t sys;
    cph_status_t st;
    bool ok;
    size_t i, klen;

    req->header_count = 0;
    req->body_len = 0;
    if (!cph_build_url(req->url, req->url_cap, cfg->base_url, o->path)) {
        return CPH_ERR_NO_SPACE;
    }
    ok = cph_req_add_header(req, "Content-Type", "application/json", false);
    klen = strlen(cfg->api_key);
    if (klen > 0) {
        cph_sbuf_t a;
        cph_sbuf_init(&a, req->auth_value, req->auth_cap);
        cph_sbuf_put(&a, o->auth_prefix);
        cph_sbuf_putn(&a, cfg->api_key, klen);
        if (cph_sbuf_finish(&a) == 0) {
            cph_secure_zero(req->auth_value, req->auth_cap);
            return CPH_ERR_NO_SPACE;
        }
        ok = ok && cph_req_add_header(req, o->auth_header, req->auth_value, true);
    }
    ok = ok && cph_req_add_extra_headers(req, cfg);
    if (!ok) {
        return CPH_ERR_NO_SPACE;
    }

    /* One system message: static part first (prefix-cache friendly), then the dynamic context. */
    cph_sbuf_init(&sys, req->scratch, req->scratch_cap);
    cph_sbuf_put(&sys, parts->static_prompt);
    cph_sbuf_put(&sys, "\n\n");
    cph_sbuf_put(&sys, parts->dynamic_prompt);
    if (cph_sbuf_finish(&sys) == 0) {
        return CPH_ERR_NO_SPACE;
    }

    root = cJSON_CreateObject();
    if (root == NULL) {
        return CPH_ERR_JSON;
    }
    ok = cJSON_AddItemToObjectCS(root, "model", cJSON_CreateStringReference(cfg->model));
    msgs = ok ? cJSON_AddArrayToObject(root, "messages") : NULL;
    ok = msgs != NULL && add_message(msgs, "system", req->scratch);
    for (i = 0; ok && i < cph_history_count(parts->history); i++) {
        const char *u, *a;
        size_t ul, al;
        ok = cph_history_get(parts->history, i, &u, &ul, &a, &al) && add_message(msgs, "user", u) &&
             add_message(msgs, "assistant", a);
    }
    if (ok && parts->people_block != NULL && parts->people_block[0] != '\0') {
        cph_sbuf_t ub;
        cph_sbuf_init(&ub, req->scratch2, req->scratch2_cap);
        cph_sbuf_put(&ub, parts->people_block);
        cph_sbuf_put(&ub, "\n\n");
        cph_sbuf_put(&ub, parts->user_text);
        if (cph_sbuf_finish(&ub) == 0) {
            cJSON_Delete(root);
            return CPH_ERR_NO_SPACE;
        }
        ok = add_message(msgs, "user", req->scratch2);
    } else {
        ok = ok && add_message(msgs, "user", parts->user_text);
    }
    if (ok && o->max_tokens_field[0] != '\0') {
        ok = cJSON_AddNumberToObject(root, o->max_tokens_field, (double)cfg->max_tokens) != NULL;
    }
    if (ok && o->response_format != CPH_RF_OFF) {
        cJSON *rf = cJSON_AddObjectToObject(root, "response_format");
        ok = rf != NULL;
        if (ok && o->response_format == CPH_RF_JSON_OBJECT) {
            ok = cJSON_AddItemToObjectCS(rf, "type", cJSON_CreateStringReference("json_object"));
        } else if (ok) {
            cJSON *js;
            ok = cJSON_AddItemToObjectCS(rf, "type", cJSON_CreateStringReference("json_schema"));
            js = ok ? cJSON_AddObjectToObject(rf, "json_schema") : NULL;
            ok = js != NULL && cJSON_AddItemToObjectCS(js, "name", cJSON_CreateStringReference("cyberpet_reply")) &&
                 cJSON_AddItemToObjectCS(js, "strict", cJSON_CreateTrue()) && schema != NULL &&
                 cph_add_schema_ref(js, schema);
        }
    }
    if (ok && req->stream) {
        ok = cJSON_AddItemToObjectCS(root, "stream", cJSON_CreateTrue());
        if (ok && o->stream_include_usage) {
            cJSON *so = cJSON_AddObjectToObject(root, "stream_options");
            ok = so != NULL && cJSON_AddItemToObjectCS(so, "include_usage", cJSON_CreateTrue());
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

static void read_usage(const cJSON *root, cph_usage_t *u)
{
    const cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
    const cJSON *det;
    if (!cJSON_IsObject(usage)) {
        return;
    }
    u->reported = cph_json_get_u32(usage, "prompt_tokens", &u->input_tokens);
    u->reported = cph_json_get_u32(usage, "completion_tokens", &u->output_tokens) || u->reported;
    det = cJSON_GetObjectItemCaseSensitive(usage, "prompt_tokens_details");
    if (cJSON_IsObject(det)) {
        (void)cph_json_get_u32(det, "cached_tokens", &u->cache_read_input_tokens);
    }
    if (u->cache_read_input_tokens == 0) {
        (void)cph_json_get_u32(usage, "prompt_cache_hit_tokens", &u->cache_read_input_tokens);
    }
}

static void oai_parse(const cph_provider_cfg_t *cfg, int status, const char *body, size_t len, cph_parse_result_t *out)
{
    bool too_complex;
    cJSON *root;
    const cJSON *choices, *c0, *msg, *content, *refusal, *finish;
    const char *fin = NULL;
    cph_outcome_t cls = cph_classify_http_status(status);

    cph_parse_result_reset(out);
    if (cls != CPH_OUT_OK) {
        out->outcome = cls;
        cph_parse_error_body(cfg, body, len, out);
        return;
    }
    root = cph_json_parse_limited(body, len, &too_complex);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        out->outcome = CPH_OUT_PROTOCOL;
        return;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "error") != NULL) {
        cJSON_Delete(root);
        out->outcome = CPH_OUT_PROTOCOL;
        cph_parse_error_body(cfg, body, len, out);
        return;
    }
    read_usage(root, &out->usage);
    choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    c0 = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    msg = cJSON_IsObject(c0) ? cJSON_GetObjectItemCaseSensitive(c0, "message") : NULL;
    if (!cJSON_IsObject(msg)) {
        cJSON_Delete(root);
        out->outcome = CPH_OUT_PROTOCOL;
        return;
    }
    finish = cJSON_GetObjectItemCaseSensitive(c0, "finish_reason");
    if (cJSON_IsString(finish)) {
        fin = finish->valuestring;
    }
    refusal = cJSON_GetObjectItemCaseSensitive(msg, "refusal");
    content = cJSON_GetObjectItemCaseSensitive(msg, "content");
    if ((cJSON_IsString(refusal) && refusal->valuestring[0] != '\0') ||
        (fin != NULL && strcmp(fin, "content_filter") == 0)) {
        if (fin != NULL) {
            cph_copy_clipped(out->error_type, sizeof(out->error_type), fin, strlen(fin));
        }
        cJSON_Delete(root);
        out->outcome = CPH_OUT_REFUSED;
        return;
    }
    if (fin != NULL && strcmp(fin, "length") == 0) {
        out->outcome = CPH_OUT_TRUNCATED;
    } else if (fin != NULL && (strcmp(fin, "tool_calls") == 0 || strcmp(fin, "function_call") == 0)) {
        cph_copy_clipped(out->error_type, sizeof(out->error_type), fin, strlen(fin));
        out->outcome = CPH_OUT_PROTOCOL;
    } else if (cJSON_IsString(content) && content->valuestring[0] != '\0') {
        /* "stop", null / absent, or a non-standard reason of a compatible server: let the validator decide */
        out->outcome = CPH_OUT_OK;
    } else {
        out->outcome = CPH_OUT_PROTOCOL;
    }
    if (cJSON_IsString(content)) {
        if (!cph_parse_result_set_text(out, content->valuestring, strlen(content->valuestring))) {
            out->outcome = CPH_OUT_RESP_OVERFLOW;
        }
    }
    cJSON_Delete(root);
}

/*
 * Streaming (`"stream": true`): `data: {chat.completion.chunk}` lines with choices[0].delta.content /
 * refusal and choices[0].finish_reason, terminated by `data: [DONE]`; with
 * stream_options.include_usage a last chunk carries usage and empty choices; a mid-stream error is a
 * data object with an "error" member. Source: official Python SDK openai 3.58.0 (_streaming.py,
 * types/chat/chat_completion_chunk.py, chat_completion_stream_options_param.py).
 * `reasoning_content` deltas (DeepSeek-style reasoning) are counted and ignored [НЕ ПРОВЕРЕНО].
 */
static void oai_stream_event(const cph_provider_cfg_t *cfg, const char *event, const char *data, size_t len,
                             cph_stream_out_t *out)
{
    bool tc;
    cJSON *root;
    const cJSON *c0, *delta, *err, *fin;
    (void)event;
    out->events++;
    if (len >= 6 && strncmp(data, "[DONE]", 6) == 0) {
        out->done = true;
        return;
    }
    root = cph_json_parse_limited(data, len, &tc);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        out->ignored++;
        return;
    }
    err = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (err != NULL && !cJSON_IsNull(err)) {
        const char *et = cph_json_get_str(err, "type");
        const char *em = cph_json_get_str(err, "message");
        if (et == NULL) {
            et = cph_json_get_str(err, "code");
        }
        out->done = true;
        out->outcome = (et != NULL && (strcmp(et, "server_error") == 0 || strcmp(et, "overloaded_error") == 0))
                           ? CPH_OUT_HTTP_SERVER
                           : CPH_OUT_PROTOCOL;
        if (et != NULL) {
            cph_copy_clipped(out->error_type, sizeof(out->error_type), et, strlen(et));
        }
        if (em != NULL) {
            cph_copy_clipped(out->error_message, sizeof(out->error_message), em, strlen(em));
            cph_redact_secret(out->error_message, cfg->api_key);
        }
        cJSON_Delete(root);
        return;
    }
    {
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "usage");
        if (cJSON_IsObject(u)) {
            const cJSON *det = cJSON_GetObjectItemCaseSensitive(u, "prompt_tokens_details");
            out->usage.reported = cph_json_get_u32(u, "prompt_tokens", &out->usage.input_tokens) || out->usage.reported;
            (void)cph_json_get_u32(u, "completion_tokens", &out->usage.output_tokens);
            if (cJSON_IsObject(det)) {
                (void)cph_json_get_u32(det, "cached_tokens", &out->usage.cache_read_input_tokens);
            }
        }
    }
    c0 = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "choices"), 0);
    delta = cJSON_GetObjectItemCaseSensitive(c0, "delta");
    if (cJSON_IsObject(delta)) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(delta, "content");
        const cJSON *refusal = cJSON_GetObjectItemCaseSensitive(delta, "refusal");
        if (cJSON_IsString(content) && content->valuestring[0] != '\0' && out->on_text != NULL) {
            out->on_text(out->user, content->valuestring, strlen(content->valuestring));
        }
        if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(delta, "reasoning_content"))) {
            out->reasoning_deltas++;
        }
        if (cJSON_IsString(refusal) && refusal->valuestring[0] != '\0') {
            out->got_stop = true;
            out->outcome = CPH_OUT_REFUSED;
        }
    }
    fin = cJSON_GetObjectItemCaseSensitive(c0, "finish_reason");
    if (cJSON_IsString(fin) && out->outcome != CPH_OUT_REFUSED) {
        const char *f = fin->valuestring;
        out->got_stop = true;
        if (strcmp(f, "length") == 0) {
            out->outcome = CPH_OUT_TRUNCATED;
        } else if (strcmp(f, "content_filter") == 0) {
            out->outcome = CPH_OUT_REFUSED;
        } else if (strcmp(f, "tool_calls") == 0 || strcmp(f, "function_call") == 0) {
            out->outcome = CPH_OUT_PROTOCOL;
        } else {
            out->outcome = CPH_OUT_OK; /* "stop" or a non-standard reason of a compatible server */
        }
        if (out->outcome != CPH_OUT_OK) {
            cph_copy_clipped(out->error_type, sizeof(out->error_type), f, strlen(f));
        }
    }
    cJSON_Delete(root);
}

const cph_adapter_t cph_adapter_openai_compat = {"openai_compat", oai_build, oai_parse, oai_stream_event};
