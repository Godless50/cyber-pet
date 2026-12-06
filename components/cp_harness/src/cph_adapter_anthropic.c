/*
 * Anthropic Messages API adapter. Every request field below comes from the claude-api skill
 * (cURL reference + structured outputs + Claude Haiku 5.5 migration notes); see the field-by-field
 * justification in components/cp_harness/README.md.
 *
 *   POST {base_url}/v1/messages
 *   x-api-key: <key>                       (secret)
 *   anthropic-version: 2026-10-21          (configurable)
 *   content-type: application/json
 *   {
 *     "model": "claude-haiku-5-5", "max_tokens": 2048,
 *     "system": [{"type":"text","text":<static>,"cache_control":{"type":"ephemeral"}},
 *                {"type":"text","text":<dynamic>}],
 *     "messages": [ ...history (user/assistant)..., {"role":"user","content":<text>} ],
 *     "output_config": {"effort":"low","format":{"type":"json_schema","schema":<contract schema>}}
 *   }
 *   No temperature/top_p/top_k (400 on API version 2026-10-21 / Haiku 5.5), no assistant prefill (400),
 *   no `fallbacks` (Haiku 5.5 has no server-side fallback), thinking omitted by default (adaptive is
 *   the model default; effort is the latency lever).
 *
 * Response: content blocks are read by type ("thinking" blocks may come first), all "text" blocks are
 * concatenated; stop_reason is checked before content: "refusal" -> REFUSED (stop_details.category
 * recorded), "max_tokens" -> TRUNCATED, "end_turn"/"stop_sequence" -> OK, anything else -> PROTOCOL.
 */
#include <string.h>

#include "cph_internal.h"
#include "cph_provider.h"

static bool add_text_block(cJSON *arr, const char *text, cph_cache_mode_t cache)
{
    cJSON *blk = cJSON_CreateObject();
    if (blk == NULL) {
        return false;
    }
    if (!cJSON_AddItemToArray(arr, blk)) {
        cJSON_Delete(blk);
        return false;
    }
    if (!cJSON_AddItemToObjectCS(blk, "type", cJSON_CreateStringReference("text")) ||
        !cJSON_AddItemToObjectCS(blk, "text", cJSON_CreateStringReference(text))) {
        return false;
    }
    if (cache != CPH_CACHE_OFF) {
        cJSON *cc = cJSON_CreateObject();
        if (cc == NULL) {
            return false;
        }
        if (!cJSON_AddItemToObjectCS(blk, "cache_control", cc)) {
            cJSON_Delete(cc);
            return false;
        }
        if (!cJSON_AddItemToObjectCS(cc, "type", cJSON_CreateStringReference("ephemeral"))) {
            return false;
        }
        if (cache == CPH_CACHE_1H && !cJSON_AddItemToObjectCS(cc, "ttl", cJSON_CreateStringReference("1h"))) {
            return false;
        }
    }
    return true;
}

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

static bool add_history(cJSON *msgs, const cph_history_t *h)
{
    size_t i;
    for (i = 0; i < cph_history_count(h); i++) {
        const char *u, *a;
        size_t ul, al;
        if (!cph_history_get(h, i, &u, &ul, &a, &al) || !add_message(msgs, "user", u) ||
            !add_message(msgs, "assistant", a)) {
            return false;
        }
    }
    return true;
}

static cph_status_t anth_build(const cph_provider_cfg_t *cfg, const cph_prompt_parts_t *parts, const void *schema,
                               cph_request_t *req)
{
    const cph_anthropic_opts_t *o = &cfg->anthropic;
    cJSON *root, *sys, *msgs, *oc;
    cph_status_t st;
    bool ok;
    size_t klen;

    req->header_count = 0;
    req->body_len = 0;
    if (!cph_build_url(req->url, req->url_cap, cfg->base_url, "/v1/messages")) {
        return CPH_ERR_NO_SPACE;
    }
    ok = cph_req_add_header(req, "content-type", "application/json", false);
    klen = strlen(cfg->api_key);
    if (klen > 0) {
        if (klen >= req->auth_cap) {
            return CPH_ERR_NO_SPACE;
        }
        memcpy(req->auth_value, cfg->api_key, klen + 1);
        ok = ok && cph_req_add_header(req, "x-api-key", req->auth_value, true);
    }
    ok = ok && cph_req_add_header(req, "anthropic-version", o->api_version, false);
    if (o->beta != NULL && o->beta[0] != '\0') {
        ok = ok && cph_req_add_header(req, "anthropic-beta", o->beta, false);
    }
    ok = ok && cph_req_add_extra_headers(req, cfg);
    if (!ok) {
        return CPH_ERR_NO_SPACE;
    }

    root = cJSON_CreateObject();
    if (root == NULL) {
        return CPH_ERR_JSON;
    }
    ok = cJSON_AddItemToObjectCS(root, "model", cJSON_CreateStringReference(cfg->model)) &&
         cJSON_AddItemToObjectCS(root, "max_tokens", cJSON_CreateNumber((double)cfg->max_tokens));
    sys = ok ? cJSON_AddArrayToObject(root, "system") : NULL;
    ok = sys != NULL && add_text_block(sys, parts->static_prompt, o->cache) &&
         add_text_block(sys, parts->dynamic_prompt, CPH_CACHE_OFF);
    msgs = ok ? cJSON_AddArrayToObject(root, "messages") : NULL;
    ok = msgs != NULL && add_history(msgs, parts->history);
    if (ok && parts->people_block != NULL && parts->people_block[0] != '\0') {
        /* untrusted data block and the user's words as two text blocks of the user turn, never in system */
        cJSON *m = cJSON_CreateObject(), *content;
        ok = m != NULL && cJSON_AddItemToArray(msgs, m);
        if (!ok) {
            cJSON_Delete(m);
        }
        ok = ok && cJSON_AddItemToObjectCS(m, "role", cJSON_CreateStringReference("user"));
        content = ok ? cJSON_AddArrayToObject(m, "content") : NULL;
        ok = content != NULL && add_text_block(content, parts->people_block, CPH_CACHE_OFF) &&
             add_text_block(content, parts->user_text, CPH_CACHE_OFF);
    } else {
        ok = ok && add_message(msgs, "user", parts->user_text);
    }
    if (ok && ((o->effort != NULL && o->effort[0] != '\0') || o->structured_output)) {
        oc = cJSON_AddObjectToObject(root, "output_config");
        ok = oc != NULL;
        if (ok && o->effort != NULL && o->effort[0] != '\0') {
            ok = cJSON_AddItemToObjectCS(oc, "effort", cJSON_CreateStringReference(o->effort));
        }
        if (ok && o->structured_output) {
            cJSON *fmt = cJSON_AddObjectToObject(oc, "format");
            ok = fmt != NULL && cJSON_AddItemToObjectCS(fmt, "type", cJSON_CreateStringReference("json_schema")) &&
                 schema != NULL && cph_add_schema_ref(fmt, schema);
        }
    }
    if (ok && req->stream) {
        ok = cJSON_AddItemToObjectCS(root, "stream", cJSON_CreateTrue());
    }
    if (ok && o->thinking != CPH_THINKING_OMIT) {
        cJSON *th = cJSON_AddObjectToObject(root, "thinking");
        ok = th != NULL && cJSON_AddItemToObjectCS(th, "type", cJSON_CreateStringReference(
                                                                   o->thinking == CPH_THINKING_ADAPTIVE ? "adaptive"
                                                                                                        : "disabled"));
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
    if (!cJSON_IsObject(usage)) {
        return;
    }
    u->reported = cph_json_get_u32(usage, "input_tokens", &u->input_tokens);
    u->reported = cph_json_get_u32(usage, "output_tokens", &u->output_tokens) || u->reported;
    (void)cph_json_get_u32(usage, "cache_read_input_tokens", &u->cache_read_input_tokens);
    (void)cph_json_get_u32(usage, "cache_creation_input_tokens", &u->cache_creation_input_tokens);
}

static void anth_parse(const cph_provider_cfg_t *cfg, int status, const char *body, size_t len,
                       cph_parse_result_t *out)
{
    bool too_complex;
    cJSON *root;
    const cJSON *content, *blk;
    const char *stop;
    cph_outcome_t cls = cph_classify_http_status(status);
    size_t total = 0;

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
    stop = cph_json_get_str(root, "stop_reason");
    content = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (stop == NULL || !cJSON_IsArray(content)) {
        cJSON_Delete(root);
        out->outcome = CPH_OUT_PROTOCOL;
        return;
    }
    if (strcmp(stop, "refusal") == 0) {
        const cJSON *sd = cJSON_GetObjectItemCaseSensitive(root, "stop_details");
        const char *cat = cJSON_IsObject(sd) ? cph_json_get_str(sd, "category") : NULL;
        if (cat != NULL) {
            cph_copy_clipped(out->error_type, sizeof(out->error_type), cat, strlen(cat));
        }
        cJSON_Delete(root);
        out->outcome = CPH_OUT_REFUSED; /* partial output of a refused turn is discarded */
        return;
    }
    cJSON_ArrayForEach(blk, content)
    {
        const char *type = cph_json_get_str(blk, "type");
        const char *text;
        size_t tl;
        if (type == NULL || strcmp(type, "text") != 0) {
            continue; /* thinking / redacted_thinking / other block types are not the answer */
        }
        text = cph_json_get_str(blk, "text");
        if (text == NULL) {
            continue;
        }
        tl = strlen(text);
        if (out->text == NULL || total + tl >= out->text_cap) {
            cJSON_Delete(root);
            out->outcome = CPH_OUT_RESP_OVERFLOW;
            out->text_len = 0;
            if (out->text != NULL && out->text_cap > 0) {
                out->text[0] = '\0';
            }
            return;
        }
        memcpy(out->text + total, text, tl);
        total += tl;
        out->text[total] = '\0';
    }
    out->text_len = total;
    if (strcmp(stop, "max_tokens") == 0) {
        out->outcome = CPH_OUT_TRUNCATED;
    } else if (strcmp(stop, "end_turn") == 0 || strcmp(stop, "stop_sequence") == 0) {
        out->outcome = total > 0 ? CPH_OUT_OK : CPH_OUT_PROTOCOL;
    } else {
        cph_copy_clipped(out->error_type, sizeof(out->error_type), stop, strlen(stop));
        out->outcome = CPH_OUT_PROTOCOL;
    }
    cJSON_Delete(root);
}

/*
 * Streaming (`"stream": true`). SSE events per the claude-api skill (Raw SSE Format: message_start,
 * content_block_start, content_block_delta with text_delta, content_block_stop, message_delta with
 * stop_reason + usage, message_stop) and the official Python SDK anthropic 2.13.0 (_streaming.py:
 * `ping` events are skipped, an `error` event carries an error body; types/raw_content_block_delta.py:
 * delta types text_delta, input_json_delta, citations_delta, thinking_delta, signature_delta).
 * With output_config.format the contract JSON arrives as text_delta in a "text" block; thinking blocks
 * (thinking_delta / signature_delta) are counted and ignored.
 */
static void anth_stream_event(const cph_provider_cfg_t *cfg, const char *event, const char *data, size_t len,
                              cph_stream_out_t *out)
{
    bool tc;
    cJSON *root;
    const char *type;
    out->events++;
    if (strcmp(event, "ping") == 0) {
        out->pings++;
        return;
    }
    root = cph_json_parse_limited(data, len, &tc);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        out->ignored++;
        return;
    }
    type = cph_json_get_str(root, "type");
    if (type == NULL) {
        type = event;
    }
    if (strcmp(event, "error") == 0 || strcmp(type, "error") == 0) {
        const cJSON *err = cJSON_GetObjectItemCaseSensitive(root, "error");
        const char *et = cph_json_get_str(err, "type");
        const char *em = cph_json_get_str(err, "message");
        out->done = true;
        out->outcome = CPH_OUT_PROTOCOL;
        if (et != NULL) {
            cph_copy_clipped(out->error_type, sizeof(out->error_type), et, strlen(et));
            if (strcmp(et, "overloaded_error") == 0 || strcmp(et, "api_error") == 0) {
                out->outcome = CPH_OUT_HTTP_SERVER;
            } else if (strcmp(et, "rate_limit_error") == 0) {
                out->outcome = CPH_OUT_HTTP_RATE_LIMIT;
            }
        }
        if (em != NULL) {
            cph_copy_clipped(out->error_message, sizeof(out->error_message), em, strlen(em));
            cph_redact_secret(out->error_message, cfg->api_key);
        }
    } else if (strcmp(type, "message_start") == 0) {
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "message"), "usage");
        if (cJSON_IsObject(u)) {
            out->usage.reported = cph_json_get_u32(u, "input_tokens", &out->usage.input_tokens) || out->usage.reported;
            (void)cph_json_get_u32(u, "cache_read_input_tokens", &out->usage.cache_read_input_tokens);
            (void)cph_json_get_u32(u, "cache_creation_input_tokens", &out->usage.cache_creation_input_tokens);
        }
    } else if (strcmp(type, "content_block_delta") == 0) {
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "delta");
        const char *dt = cph_json_get_str(d, "type");
        if (dt != NULL && strcmp(dt, "text_delta") == 0) {
            const char *t = cph_json_get_str(d, "text");
            if (t != NULL && out->on_text != NULL) {
                out->on_text(out->user, t, strlen(t));
            }
        } else if (dt != NULL && (strcmp(dt, "thinking_delta") == 0 || strcmp(dt, "signature_delta") == 0)) {
            out->thinking_deltas++;
        } else {
            out->ignored++;
        }
    } else if (strcmp(type, "message_delta") == 0) {
        const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "delta");
        const char *sr = cph_json_get_str(d, "stop_reason");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "usage");
        if (cJSON_IsObject(u)) {
            out->usage.reported = cph_json_get_u32(u, "output_tokens", &out->usage.output_tokens) || out->usage.reported;
        }
        if (sr != NULL) {
            out->got_stop = true;
            if (strcmp(sr, "end_turn") == 0 || strcmp(sr, "stop_sequence") == 0) {
                out->outcome = CPH_OUT_OK;
            } else if (strcmp(sr, "max_tokens") == 0) {
                out->outcome = CPH_OUT_TRUNCATED;
            } else if (strcmp(sr, "refusal") == 0) {
                const cJSON *sd = cJSON_GetObjectItemCaseSensitive(d, "stop_details");
                const char *cat = cJSON_IsObject(sd) ? cph_json_get_str(sd, "category") : NULL;
                out->outcome = CPH_OUT_REFUSED;
                if (cat != NULL) {
                    cph_copy_clipped(out->error_type, sizeof(out->error_type), cat, strlen(cat));
                }
            } else {
                out->outcome = CPH_OUT_PROTOCOL;
                cph_copy_clipped(out->error_type, sizeof(out->error_type), sr, strlen(sr));
            }
        }
    } else if (strcmp(type, "message_stop") == 0) {
        out->done = true;
    } else if (strcmp(type, "content_block_start") != 0 && strcmp(type, "content_block_stop") != 0) {
        out->ignored++;
    }
    cJSON_Delete(root);
}

const cph_adapter_t cph_adapter_anthropic = {"anthropic", anth_build, anth_parse, anth_stream_event};
