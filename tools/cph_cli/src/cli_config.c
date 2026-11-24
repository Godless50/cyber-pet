#define _POSIX_C_SOURCE 200809L

#include "cli_config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"

static int fail(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
    return -1;
}

static char *read_text_file(const char *path, size_t max, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    size_t n;
    if (f == NULL) {
        return NULL;
    }
    buf = (char *)malloc(max + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, max, f);
    if (fgetc(f) != EOF) { /* too large */
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    buf[n] = '\0';
    if (len_out != NULL) {
        *len_out = n;
    }
    return buf;
}

/* Verifies that every key of obj is in allowed (NULL-terminated) or starts with '_'. */
static int check_keys(const cJSON *obj, const char *const *allowed, const char *where, char *err, size_t cap)
{
    const cJSON *it;
    cJSON_ArrayForEach(it, obj)
    {
        const char *const *a;
        int ok = it->string != NULL && it->string[0] == '_';
        for (a = allowed; !ok && *a != NULL; a++) {
            ok = strcmp(it->string, *a) == 0;
        }
        if (!ok) {
            return fail(err, cap, "%s: unknown key \"%s\"", where, it->string != NULL ? it->string : "?");
        }
    }
    return 0;
}

static int get_str(const cJSON *o, const char *k, const char **out, int required, char *err, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it == NULL || cJSON_IsNull(it)) {
        return required ? fail(err, cap, "missing string \"%s\"", k) : 0;
    }
    if (!cJSON_IsString(it)) {
        return fail(err, cap, "\"%s\" must be a string", k);
    }
    *out = it->valuestring;
    return 0;
}

static int get_u32(const cJSON *o, const char *k, uint32_t *out, uint32_t lo, uint32_t hi, char *err, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it == NULL) {
        return 0;
    }
    if (!cJSON_IsNumber(it) || it->valuedouble < (double)lo || it->valuedouble > (double)hi ||
        it->valuedouble != (double)(uint32_t)it->valuedouble) {
        return fail(err, cap, "\"%s\" must be an integer in %u..%u", k, (unsigned)lo, (unsigned)hi);
    }
    *out = (uint32_t)it->valuedouble;
    return 0;
}

static int get_bool(const cJSON *o, const char *k, bool *out, char *err, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it == NULL) {
        return 0;
    }
    if (!cJSON_IsBool(it)) {
        return fail(err, cap, "\"%s\" must be true or false", k);
    }
    *out = cJSON_IsTrue(it) ? true : false;
    return 0;
}

static int pick(const char *v, const char *const *names, int *out, const char *k, char *err, size_t cap)
{
    int i;
    for (i = 0; names[i] != NULL; i++) {
        if (strcmp(v, names[i]) == 0) {
            *out = i;
            return 0;
        }
    }
    return fail(err, cap, "\"%s\": unsupported value \"%s\"", k, v);
}

static int load_anthropic(const cJSON *o, cph_anthropic_opts_t *a, char *err, size_t cap)
{
    static const char *const keys[] = {"api_version", "effort", "thinking", "cache", "structured_output", "beta", NULL};
    static const char *const thinking[] = {"omit", "adaptive", "disabled", NULL};
    static const char *const cache[] = {"off", "5m", "1h", NULL};
    const char *s = NULL;
    int v = 0;
    if (o == NULL) {
        return 0;
    }
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"anthropic\" must be an object");
    }
    if (check_keys(o, keys, "anthropic", err, cap) || get_str(o, "api_version", &a->api_version, 0, err, cap) ||
        get_str(o, "effort", &a->effort, 0, err, cap) || get_str(o, "beta", &a->beta, 0, err, cap) ||
        get_bool(o, "structured_output", &a->structured_output, err, cap)) {
        return -1;
    }
    if (get_str(o, "thinking", &s, 0, err, cap)) {
        return -1;
    }
    if (s != NULL) {
        if (pick(s, thinking, &v, "thinking", err, cap)) {
            return -1;
        }
        a->thinking = (cph_thinking_mode_t)v;
    }
    s = NULL;
    if (get_str(o, "cache", &s, 0, err, cap)) {
        return -1;
    }
    if (s != NULL) {
        if (pick(s, cache, &v, "cache", err, cap)) {
            return -1;
        }
        a->cache = (cph_cache_mode_t)v;
    }
    return 0;
}

static int load_openai(const cJSON *o, cph_openai_opts_t *p, char *err, size_t cap)
{
    static const char *const keys[] = {"path", "auth_header", "auth_prefix", "response_format", "max_tokens_field", NULL};
    static const char *const rf[] = {"off", "json_object", "json_schema", NULL};
    const char *s = NULL;
    int v = 0;
    if (o == NULL) {
        return 0;
    }
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"openai\" must be an object");
    }
    if (check_keys(o, keys, "openai", err, cap) || get_str(o, "path", &p->path, 0, err, cap) ||
        get_str(o, "auth_header", &p->auth_header, 0, err, cap) || get_str(o, "auth_prefix", &p->auth_prefix, 0, err, cap) ||
        get_str(o, "max_tokens_field", &p->max_tokens_field, 0, err, cap) || get_str(o, "response_format", &s, 0, err, cap)) {
        return -1;
    }
    if (s != NULL) {
        if (pick(s, rf, &v, "response_format", err, cap)) {
            return -1;
        }
        p->response_format = (cph_response_format_t)v;
    }
    return 0;
}

static int load_provider(cli_config_t *c, size_t i, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"name", "adapter", "base_url", "model", "key_env", "timeout_ms", "max_attempts",
                                       "max_tokens", "allow_http", "extra_headers", "public_headers", "extra_body", "anthropic",
                                       "openai", "stream", "stall_timeout_ms", NULL};
    cph_provider_t *p = &c->providers[i];
    const char *adapter = NULL, *env = NULL, *val;
    const cJSON *xh, *xb;
    uint32_t u;
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "providers[%u] must be an object", (unsigned)i);
    }
    cph_provider_cfg_defaults(&p->cfg);
    if (check_keys(o, keys, "provider", err, cap) || get_str(o, "name", &p->cfg.name, 1, err, cap) ||
        get_str(o, "adapter", &adapter, 1, err, cap) || get_str(o, "base_url", &p->cfg.base_url, 1, err, cap) ||
        get_str(o, "model", &p->cfg.model, 1, err, cap) || get_str(o, "key_env", &env, 0, err, cap) ||
        get_u32(o, "timeout_ms", &p->cfg.timeout_ms, 100, 120000, err, cap) ||
        get_u32(o, "max_tokens", &p->cfg.max_tokens, 16, 128000, err, cap) ||
        get_bool(o, "allow_http", &p->cfg.allow_http, err, cap)) {
        return -1;
    }
    u = p->cfg.max_attempts;
    if (get_u32(o, "max_attempts", &u, 1, 4, err, cap)) {
        return -1;
    }
    p->cfg.max_attempts = (uint8_t)u;
    p->adapter = cph_adapter_find(adapter);
    if (p->adapter == NULL) {
        return fail(err, cap, "provider \"%s\": unknown adapter \"%s\" (anthropic | openai_compat)", p->cfg.name, adapter);
    }
    if (load_anthropic(cJSON_GetObjectItemCaseSensitive(o, "anthropic"), &p->cfg.anthropic, err, cap) ||
        load_openai(cJSON_GetObjectItemCaseSensitive(o, "openai"), &p->cfg.openai, err, cap)) {
        return -1;
    }
    xh = cJSON_GetObjectItemCaseSensitive(o, "extra_headers");
    if (xh != NULL) {
        const cJSON *h;
        if (!cJSON_IsObject(xh)) {
            return fail(err, cap, "\"extra_headers\" must be an object of strings");
        }
        cJSON_ArrayForEach(h, xh)
        {
            if (h->string[0] == '_') {
                continue;
            }
            if (!cJSON_IsString(h) || p->cfg.extra_header_count >= CPH_MAX_EXTRA_HEADERS) {
                return fail(err, cap, "\"extra_headers\": string values only, at most %u", (unsigned)CPH_MAX_EXTRA_HEADERS);
            }
            c->headers[i][p->cfg.extra_header_count].name = h->string;
            c->headers[i][p->cfg.extra_header_count].value = h->valuestring;
            /* secret unless listed in "public_headers": extra headers often carry tokens
             * (gateways, org ids) and must never appear in dump-request output or logs */
            c->headers[i][p->cfg.extra_header_count].secret = true;
            p->cfg.extra_header_count++;
        }
        p->cfg.extra_headers = c->headers[i];
    }
    {
        const cJSON *ph = cJSON_GetObjectItemCaseSensitive(o, "public_headers"), *n;
        if (ph != NULL) {
            if (!cJSON_IsArray(ph)) {
                return fail(err, cap, "\"public_headers\" must be an array of header names");
            }
            cJSON_ArrayForEach(n, ph)
            {
                size_t k;
                bool found = false;
                if (!cJSON_IsString(n)) {
                    return fail(err, cap, "\"public_headers\" must be an array of header names");
                }
                for (k = 0; k < p->cfg.extra_header_count; k++) {
                    if (strcasecmp(c->headers[i][k].name, n->valuestring) == 0) {
                        c->headers[i][k].secret = false;
                        found = true;
                    }
                }
                if (!found) {
                    return fail(err, cap, "\"public_headers\": \"%s\" is not in extra_headers", n->valuestring);
                }
            }
        }
    }
    if (get_bool(o, "stream", &p->cfg.stream, err, cap) ||
        get_u32(o, "stall_timeout_ms", &p->cfg.stall_timeout_ms, 100, 120000, err, cap)) {
        return -1;
    }
    xb = cJSON_GetObjectItemCaseSensitive(o, "extra_body");
    if (xb != NULL) {
        if (!cJSON_IsObject(xb)) {
            return fail(err, cap, "\"extra_body\" must be an object");
        }
        {
            /* "_..." keys are comments: never send them to the provider */
            cJSON *it2 = xb->child;
            while (it2 != NULL) {
                cJSON *next = it2->next;
                if (it2->string != NULL && it2->string[0] == '_') {
                    cJSON_Delete(cJSON_DetachItemViaPointer((cJSON *)xb, it2));
                }
                it2 = next;
            }
        }
        if (cJSON_GetArraySize(xb) > 0) {
            c->extra_body[i] = cJSON_PrintUnformatted(xb);
            if (c->extra_body[i] == NULL) {
                return fail(err, cap, "out of memory");
            }
            p->cfg.extra_body_json = c->extra_body[i];
        }
    }
    c->key_env[i] = env;
    p->cfg.api_key = "";
    if (env != NULL && env[0] != '\0') {
        val = getenv(env);
        if (val != NULL && val[0] != '\0') {
            size_t n = strlen(val);
            c->keys[i] = (char *)malloc(n + 1);
            if (c->keys[i] == NULL) {
                return fail(err, cap, "out of memory");
            }
            memcpy(c->keys[i], val, n + 1);
            p->cfg.api_key = c->keys[i];
            c->key_present[i] = 1;
        }
    }
    return 0;
}

static int load_context(cli_config_t *c, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"battery_pct", "lifted", "moving", "hour", "minute", "speaker_name",
                                       "speaker_maturity", "child_present_nearby", "memory_facts", NULL};
    const cJSON *it;
    uint32_t u;
    c->ctx = cph_context_default();
    if (o == NULL) {
        return 0;
    }
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"context\" must be an object");
    }
    if (check_keys(o, keys, "context", err, cap)) {
        return -1;
    }
    u = 0;
    if (cJSON_GetObjectItemCaseSensitive(o, "battery_pct") != NULL) {
        if (get_u32(o, "battery_pct", &u, 0, 100, err, cap)) {
            return -1;
        }
        c->ctx.battery_pct = (int16_t)u;
    }
    if (cJSON_GetObjectItemCaseSensitive(o, "hour") != NULL) {
        if (get_u32(o, "hour", &u, 0, 23, err, cap)) {
            return -1;
        }
        c->ctx.hour = (int8_t)u;
        u = 0;
        if (get_u32(o, "minute", &u, 0, 59, err, cap)) {
            return -1;
        }
        c->ctx.minute = (int8_t)u;
    }
    if (get_bool(o, "lifted", &c->ctx.lifted, err, cap) || get_bool(o, "moving", &c->ctx.moving, err, cap) ||
        get_bool(o, "child_present_nearby", &c->ctx.child_present_nearby, err, cap) ||
        get_str(o, "speaker_name", &c->ctx.speaker_name, 0, err, cap)) {
        return -1;
    }
    it = cJSON_GetObjectItemCaseSensitive(o, "speaker_maturity");
    if (it != NULL) {
        if (!cJSON_IsNumber(it) || it->valuedouble < 0.0 || it->valuedouble > 1.0) {
            return fail(err, cap, "\"speaker_maturity\" must be a number 0..1");
        }
        c->ctx.speaker_maturity = (float)it->valuedouble;
    }
    it = cJSON_GetObjectItemCaseSensitive(o, "memory_facts");
    if (it != NULL) {
        const cJSON *f;
        size_t n = 0;
        if (!cJSON_IsArray(it)) {
            return fail(err, cap, "\"memory_facts\" must be an array of strings");
        }
        cJSON_ArrayForEach(f, it)
        {
            if (!cJSON_IsString(f) || n >= CPH_MEMORY_FACTS_MAX) {
                return fail(err, cap, "\"memory_facts\": strings only, at most %u", (unsigned)CPH_MEMORY_FACTS_MAX);
            }
            c->facts[n++] = f->valuestring;
        }
        c->ctx.memory_facts = c->facts;
        c->ctx.memory_fact_count = n;
    }
    return 0;
}

static int load_key(cli_config_t *c, int slot, const char *env, const char **dst, char *err, size_t cap)
{
    const char *val;
    c->speech_key_env[slot] = env;
    *dst = "";
    if (env == NULL || env[0] == '\0') {
        return 0;
    }
    val = getenv(env);
    if (val != NULL && val[0] != '\0') {
        size_t n = strlen(val);
        c->speech_keys[slot] = (char *)malloc(n + 1);
        if (c->speech_keys[slot] == NULL) {
            return fail(err, cap, "out of memory");
        }
        memcpy(c->speech_keys[slot], val, n + 1);
        *dst = c->speech_keys[slot];
    }
    return 0;
}

static int load_models(const cJSON *o, const char **models, size_t *count, char *err, size_t cap)
{
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(o, "models"), *it;
    size_t n = 0;
    if (m == NULL) {
        return 0;
    }
    if (!cJSON_IsArray(m) || cJSON_GetArraySize(m) < 1 || cJSON_GetArraySize(m) > (int)CPH_SPEECH_MAX_MODELS) {
        return fail(err, cap, "\"models\" must be an array of 1..%u strings", (unsigned)CPH_SPEECH_MAX_MODELS);
    }
    cJSON_ArrayForEach(it, m)
    {
        if (!cJSON_IsString(it)) {
            return fail(err, cap, "\"models\" must contain strings");
        }
        models[n++] = it->valuestring;
    }
    *count = n;
    return 0;
}

static int get_pct(const cJSON *o, const char *k, int16_t *out, double max, char *err, size_t cap)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, k);
    if (it == NULL || cJSON_IsNull(it)) {
        return 0;
    }
    if (!cJSON_IsNumber(it) || it->valuedouble < 0.0 || it->valuedouble > max) {
        return fail(err, cap, "\"%s\" must be a number 0..%.1f", k, max);
    }
    *out = (int16_t)(it->valuedouble * 100.0 + 0.5);
    return 0;
}

static int load_stt(cli_config_t *c, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"adapter", "base_url", "key_env", "auth_scheme", "models", "language",
                                       "container", "content_type", "smart_format", "punctuate", "extra_query",
                                       "timeout_ms", "max_attempts", "deadline_ms", "allow_http", "sample_rate", NULL};
    static const char *const containers[] = {"wav", "raw", NULL};
    const char *adapter = "deepgram", *env = NULL, *cont = NULL;
    uint32_t u;
    int v = 0;
    cph_stt_cfg_defaults(&c->stt);
    c->stt_deadline_ms = 7000;
    if (!cJSON_IsObject(o) || check_keys(o, keys, "stt", err, cap) || get_str(o, "adapter", &adapter, 0, err, cap) ||
        get_str(o, "base_url", &c->stt.base_url, 0, err, cap) || get_str(o, "key_env", &env, 0, err, cap) ||
        get_str(o, "auth_scheme", &c->stt.auth_scheme, 0, err, cap) || get_str(o, "language", &c->stt.language, 0, err, cap) ||
        get_str(o, "content_type", &c->stt.content_type, 0, err, cap) ||
        get_str(o, "extra_query", &c->stt.extra_query, 0, err, cap) || get_str(o, "container", &cont, 0, err, cap) ||
        get_bool(o, "smart_format", &c->stt.smart_format, err, cap) || get_bool(o, "punctuate", &c->stt.punctuate, err, cap) ||
        get_bool(o, "allow_http", &c->stt.allow_http, err, cap) ||
        get_u32(o, "timeout_ms", &c->stt.timeout_ms, 100, 120000, err, cap) ||
        get_u32(o, "deadline_ms", &c->stt_deadline_ms, 500, 300000, err, cap) ||
        get_u32(o, "sample_rate", &c->stt.format.sample_rate, 8000, 48000, err, cap) ||
        load_models(o, c->stt.models, &c->stt.model_count, err, cap)) {
        return cJSON_IsObject(o) ? -1 : fail(err, cap, "\"stt\" must be an object");
    }
    u = c->stt.max_attempts;
    if (get_u32(o, "max_attempts", &u, 1, 4, err, cap)) {
        return -1;
    }
    c->stt.max_attempts = (uint8_t)u;
    if (cont != NULL) {
        if (pick(cont, containers, &v, "container", err, cap)) {
            return -1;
        }
        c->stt.container = (cph_stt_container_t)v;
    }
    c->stt_adapter = cph_stt_adapter_find(adapter);
    if (c->stt_adapter == NULL) {
        return fail(err, cap, "stt: unknown adapter \"%s\" (deepgram)", adapter);
    }
    c->has_stt = true;
    return load_key(c, 0, env, &c->stt.api_key, err, cap);
}

static int load_live(cli_config_t *c, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"host", "port", "tls", "path", "key_env", "auth_scheme", "model", "language",
                                       "interim_results", "endpointing_ms", "utterance_end_ms", "vad_events",
                                       "smart_format", "punctuate", "extra_query", "connect_timeout_ms",
                                       "write_timeout_ms", "keepalive_ms", "finalize_timeout_ms", "sample_rate",
                                       "allow_insecure", NULL};
    const char *env = c->speech_key_env[0];
    const cJSON *ep;
    uint32_t u;
    cph_stt_stream_cfg_defaults(&c->live);
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"stt_live\" must be an object");
    }
    if (check_keys(o, keys, "stt_live", err, cap) || get_str(o, "host", &c->live.host, 0, err, cap) ||
        get_str(o, "path", &c->live.path, 0, err, cap) || get_str(o, "key_env", &env, 0, err, cap) ||
        get_str(o, "auth_scheme", &c->live.auth_scheme, 0, err, cap) || get_str(o, "model", &c->live.model, 0, err, cap) ||
        get_str(o, "language", &c->live.language, 0, err, cap) ||
        get_str(o, "extra_query", &c->live.extra_query, 0, err, cap) || get_bool(o, "tls", &c->live.tls, err, cap) ||
        get_bool(o, "allow_insecure", &c->live.allow_insecure, err, cap) ||
        get_bool(o, "interim_results", &c->live.interim_results, err, cap) ||
        get_bool(o, "vad_events", &c->live.vad_events, err, cap) ||
        get_bool(o, "smart_format", &c->live.smart_format, err, cap) ||
        get_bool(o, "punctuate", &c->live.punctuate, err, cap) ||
        get_u32(o, "utterance_end_ms", &c->live.utterance_end_ms, 0, 60000, err, cap) ||
        get_u32(o, "connect_timeout_ms", &c->live.connect_timeout_ms, 100, 60000, err, cap) ||
        get_u32(o, "write_timeout_ms", &c->live.write_timeout_ms, 1, 10000, err, cap) ||
        get_u32(o, "keepalive_ms", &c->live.keepalive_ms, 500, 600000, err, cap) ||
        get_u32(o, "finalize_timeout_ms", &c->live.finalize_timeout_ms, 100, 60000, err, cap) ||
        get_u32(o, "sample_rate", &c->live.format.sample_rate, 8000, 48000, err, cap)) {
        return -1;
    }
    u = c->live.port;
    if (get_u32(o, "port", &u, 1, 65535, err, cap)) {
        return -1;
    }
    c->live.port = (uint16_t)u;
    ep = cJSON_GetObjectItemCaseSensitive(o, "endpointing_ms");
    if (ep != NULL) {
        if (cJSON_IsFalse(ep)) {
            c->live.endpointing_ms = -1;
        } else if (cJSON_IsNumber(ep) && ep->valuedouble >= 0 && ep->valuedouble <= 60000) {
            c->live.endpointing_ms = (int32_t)ep->valuedouble;
        } else {
            return fail(err, cap, "\"endpointing_ms\" must be 0..60000 or false");
        }
    }
    c->has_live = true;
    if (env == c->speech_key_env[0] && c->stt.api_key != NULL && c->stt.api_key[0] != '\0') {
        c->speech_key_env[1] = env;
        c->live.api_key = c->stt.api_key;
        return 0;
    }
    return load_key(c, 1, env, &c->live.api_key, err, cap);
}

static int load_tts(cli_config_t *c, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"adapter", "base_url", "key_env", "auth_header", "voice_id", "models",
                                       "output_format", "sample_rate", "language_code", "language_code_skip",
                                       "stability", "similarity_boost", "style", "speed", "use_speaker_boost",
                                       "optimize_streaming_latency", "extra_query", "extra_body", "timeout_ms",
                                       "max_attempts", "max_text_bytes", "deadline_ms", "allow_http", NULL};
    const char *adapter = "elevenlabs", *env = NULL;
    const cJSON *it;
    uint32_t u;
    cph_tts_cfg_defaults(&c->tts);
    c->tts_deadline_ms = 20000;
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"tts\" must be an object");
    }
    if (check_keys(o, keys, "tts", err, cap) || get_str(o, "adapter", &adapter, 0, err, cap) ||
        get_str(o, "base_url", &c->tts.base_url, 0, err, cap) || get_str(o, "key_env", &env, 0, err, cap) ||
        get_str(o, "auth_header", &c->tts.auth_header, 0, err, cap) || get_str(o, "voice_id", &c->tts.voice_id, 1, err, cap) ||
        get_str(o, "output_format", &c->tts.output_format, 0, err, cap) ||
        get_str(o, "language_code", &c->tts.language_code, 0, err, cap) ||
        get_str(o, "language_code_skip", &c->tts.language_code_skip, 0, err, cap) ||
        get_str(o, "extra_query", &c->tts.extra_query, 0, err, cap) ||
        get_bool(o, "allow_http", &c->tts.allow_http, err, cap) ||
        get_u32(o, "sample_rate", &c->tts.format.sample_rate, 8000, 48000, err, cap) ||
        get_u32(o, "timeout_ms", &c->tts.timeout_ms, 100, 300000, err, cap) ||
        get_u32(o, "deadline_ms", &c->tts_deadline_ms, 500, 600000, err, cap) ||
        get_pct(o, "stability", &c->tts.stability_pct, 1.0, err, cap) ||
        get_pct(o, "similarity_boost", &c->tts.similarity_pct, 1.0, err, cap) ||
        get_pct(o, "style", &c->tts.style_pct, 1.0, err, cap) || get_pct(o, "speed", &c->tts.speed_pct, 4.0, err, cap) ||
        load_models(o, c->tts.models, &c->tts.model_count, err, cap)) {
        return -1;
    }
    u = c->tts.max_attempts;
    if (get_u32(o, "max_attempts", &u, 1, 4, err, cap)) {
        return -1;
    }
    c->tts.max_attempts = (uint8_t)u;
    u = c->tts.max_text_bytes;
    if (get_u32(o, "max_text_bytes", &u, 1, CPH_TTS_TEXT_MAX_BYTES, err, cap)) {
        return -1;
    }
    c->tts.max_text_bytes = (uint16_t)u;
    it = cJSON_GetObjectItemCaseSensitive(o, "use_speaker_boost");
    if (it != NULL) {
        if (!cJSON_IsBool(it)) {
            return fail(err, cap, "\"use_speaker_boost\" must be true or false");
        }
        c->tts.use_speaker_boost = cJSON_IsTrue(it) ? 1 : 0;
    }
    it = cJSON_GetObjectItemCaseSensitive(o, "optimize_streaming_latency");
    if (it != NULL) {
        if (!cJSON_IsNumber(it) || it->valuedouble < 0 || it->valuedouble > 4) {
            return fail(err, cap, "\"optimize_streaming_latency\" must be 0..4");
        }
        c->tts.optimize_streaming_latency = (int8_t)it->valuedouble;
    }
    it = cJSON_GetObjectItemCaseSensitive(o, "extra_body");
    if (it != NULL) {
        if (!cJSON_IsObject(it)) {
            return fail(err, cap, "\"extra_body\" must be an object");
        }
        {
            cJSON *x = it->child;
            while (x != NULL) {
                cJSON *next = x->next;
                if (x->string != NULL && x->string[0] == '_') {
                    cJSON_Delete(cJSON_DetachItemViaPointer((cJSON *)it, x));
                }
                x = next;
            }
        }
        c->extra_tts_body = cJSON_GetArraySize(it) > 0 ? cJSON_PrintUnformatted(it) : NULL;
        c->tts.extra_body_json = c->extra_tts_body;
    }
    c->tts_adapter = cph_tts_adapter_find(adapter);
    if (c->tts_adapter == NULL) {
        return fail(err, cap, "tts: unknown adapter \"%s\" (elevenlabs)", adapter);
    }
    c->has_tts = true;
    return load_key(c, 2, env, &c->tts.api_key, err, cap);
}

/* "tts_ws": ElevenLabs stream-input WebSocket; voice / key default to the "tts" section */
static int load_tts_ws(cli_config_t *c, const cJSON *o, char *err, size_t cap)
{
    static const char *const keys[] = {"host", "port", "tls", "allow_insecure", "key_env", "voice_id", "model_id",
                                       "language_code", "output_format", "sample_rate", "inactivity_timeout_s",
                                       "auto_mode", "chunk_length_schedule", "stability", "similarity_boost", "style",
                                       "speed", "extra_query", "connect_timeout_ms", "write_timeout_ms",
                                       "keepalive_ms", "preopen", NULL};
    const char *env = c->speech_key_env[2];
    const cJSON *sch, *it;
    uint32_t u;
    size_t i = 0;
    int16_t pct;
    cph_tts_ws_cfg_defaults(&c->tts_ws);
    if (!cJSON_IsObject(o)) {
        return fail(err, cap, "\"tts_ws\" must be an object");
    }
    if (c->has_tts) {
        c->tts_ws.voice_id = c->tts.voice_id;
    }
    u = c->tts_ws.port;
    if (check_keys(o, keys, "tts_ws", err, cap) || get_str(o, "host", &c->tts_ws.host, 0, err, cap) ||
        get_u32(o, "port", &u, 1, 65535, err, cap) || get_bool(o, "tls", &c->tts_ws.tls, err, cap) ||
        get_bool(o, "allow_insecure", &c->tts_ws.allow_insecure, err, cap) || get_str(o, "key_env", &env, 0, err, cap) ||
        get_str(o, "voice_id", &c->tts_ws.voice_id, c->has_tts ? 0 : 1, err, cap) ||
        get_str(o, "model_id", &c->tts_ws.model_id, 0, err, cap) ||
        get_str(o, "language_code", &c->tts_ws.language_code, 0, err, cap) ||
        get_str(o, "output_format", &c->tts_ws.output_format, 0, err, cap) ||
        get_str(o, "extra_query", &c->tts_ws.extra_query, 0, err, cap) ||
        get_u32(o, "sample_rate", &c->tts_ws.format.sample_rate, 8000, 48000, err, cap) ||
        get_bool(o, "auto_mode", &c->tts_ws.auto_mode, err, cap) ||
        get_u32(o, "connect_timeout_ms", &c->tts_ws.connect_timeout_ms, 100, 60000, err, cap) ||
        get_u32(o, "write_timeout_ms", &c->tts_ws.write_timeout_ms, 10, 10000, err, cap) ||
        get_u32(o, "keepalive_ms", &c->tts_ws.keepalive_ms, 1000, 170000, err, cap) ||
        get_bool(o, "preopen", &c->tts_ws_preopen, err, cap)) {
        return -1;
    }
    c->tts_ws.port = (uint16_t)u;
    u = c->tts_ws.inactivity_timeout_s;
    if (get_u32(o, "inactivity_timeout_s", &u, 0, 180, err, cap)) {
        return -1;
    }
    c->tts_ws.inactivity_timeout_s = (uint16_t)u;
    {
        static const char *const vs[] = {"stability", "similarity_boost", "style", "speed"};
        float *dst[4];
        size_t k;
        dst[0] = &c->tts_ws.stability;
        dst[1] = &c->tts_ws.similarity_boost;
        dst[2] = &c->tts_ws.style;
        dst[3] = &c->tts_ws.speed;
        for (k = 0; k < 4; k++) {
            pct = -1;
            if (get_pct(o, vs[k], &pct, k == 3 ? 2.0 : 1.0, err, cap)) {
                return -1;
            }
            if (pct >= 0) {
                *dst[k] = (float)pct / 100.0f;
            }
        }
    }
    sch = cJSON_GetObjectItemCaseSensitive(o, "chunk_length_schedule");
    if (sch != NULL) {
        if (!cJSON_IsArray(sch) || cJSON_GetArraySize(sch) > 4) {
            return fail(err, cap, "\"chunk_length_schedule\": up to 4 numbers 50..500");
        }
        cJSON_ArrayForEach(it, sch)
        {
            if (!cJSON_IsNumber(it) || it->valuedouble < 50 || it->valuedouble > 500) {
                return fail(err, cap, "\"chunk_length_schedule\": up to 4 numbers 50..500");
            }
            c->tts_ws.chunk_schedule[i++] = (uint16_t)it->valuedouble;
        }
    }
    c->has_tts_ws = true;
    if (env == c->speech_key_env[2] && c->tts.api_key != NULL && c->tts.api_key[0] != '\0') {
        c->speech_key_env[3] = env;
        c->tts_ws.api_key = c->tts.api_key;
        return 0;
    }
    return load_key(c, 3, env, &c->tts_ws.api_key, err, cap);
}

int cli_config_load(cli_config_t *c, const char *path, char *err, size_t errcap)
{
    static const char *const keys[] = {"total_deadline_ms", "min_attempt_ms", "breaker_threshold", "breaker_cooldown_ms",
                                       "persona_file", "providers", "context", "stt", "stt_live", "tts", "tts_ws", NULL};
    size_t len = 0;
    char *text;
    cJSON *root;
    const cJSON *provs, *p;
    const char *persona_file = NULL;
    uint32_t u;
    memset(c, 0, sizeof(*c));
    c->total_deadline_ms = 8000;
    c->min_attempt_ms = 700;
    c->breaker_threshold = 3;
    c->breaker_cooldown_ms = 30000;
    text = read_text_file(path, 1u << 20, &len);
    if (text == NULL) {
        return fail(err, errcap, "cannot read config file %s", path);
    }
    root = cJSON_ParseWithLength(text, len);
    free(text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return fail(err, errcap, "%s: not a JSON object", path);
    }
    c->root = root;
    if (check_keys(root, keys, "config", err, errcap) ||
        get_u32(root, "total_deadline_ms", &c->total_deadline_ms, 500, 120000, err, errcap) ||
        get_u32(root, "min_attempt_ms", &c->min_attempt_ms, 0, 120000, err, errcap) ||
        get_u32(root, "breaker_cooldown_ms", &c->breaker_cooldown_ms, 0, 3600000, err, errcap) ||
        get_str(root, "persona_file", &persona_file, 0, err, errcap)) {
        return -1;
    }
    u = c->breaker_threshold;
    if (get_u32(root, "breaker_threshold", &u, 1, 100, err, errcap)) {
        return -1;
    }
    c->breaker_threshold = (uint8_t)u;
    if (persona_file != NULL) {
        c->persona = read_text_file(persona_file, CPH_PERSONA_MAX_BYTES, NULL);
        if (c->persona == NULL) {
            return fail(err, errcap, "cannot read persona_file %s (max %u bytes)", persona_file,
                        (unsigned)CPH_PERSONA_MAX_BYTES);
        }
    }
    provs = cJSON_GetObjectItemCaseSensitive(root, "providers");
    if (provs != NULL &&
        (!cJSON_IsArray(provs) || cJSON_GetArraySize(provs) < 1 || cJSON_GetArraySize(provs) > (int)CPH_MAX_PROVIDERS)) {
        return fail(err, errcap, "\"providers\" must be an array of 1..%u providers", (unsigned)CPH_MAX_PROVIDERS);
    }
    cJSON_ArrayForEach(p, provs)
    {
        if (load_provider(c, c->provider_count, p, err, errcap)) {
            return -1;
        }
        c->provider_count++;
    }
    c->has_context = cJSON_GetObjectItemCaseSensitive(root, "context") != NULL;
    if (load_context(c, cJSON_GetObjectItemCaseSensitive(root, "context"), err, errcap)) {
        return -1;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "stt") != NULL &&
        load_stt(c, cJSON_GetObjectItemCaseSensitive(root, "stt"), err, errcap)) {
        return -1;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "stt_live") != NULL &&
        load_live(c, cJSON_GetObjectItemCaseSensitive(root, "stt_live"), err, errcap)) {
        return -1;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "tts") != NULL &&
        load_tts(c, cJSON_GetObjectItemCaseSensitive(root, "tts"), err, errcap)) {
        return -1;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "tts_ws") != NULL &&
        load_tts_ws(c, cJSON_GetObjectItemCaseSensitive(root, "tts_ws"), err, errcap)) {
        return -1;
    }
    return 0;
}

void cli_config_free(cli_config_t *c)
{
    size_t i;
    for (i = 0; i < CPH_MAX_PROVIDERS; i++) {
        if (c->keys[i] != NULL) {
            cph_secure_zero(c->keys[i], strlen(c->keys[i]));
            free(c->keys[i]);
        }
        cJSON_free(c->extra_body[i]);
    }
    for (i = 0; i < 4; i++) {
        if (c->speech_keys[i] != NULL) {
            cph_secure_zero(c->speech_keys[i], strlen(c->speech_keys[i]));
            free(c->speech_keys[i]);
        }
    }
    cJSON_free(c->extra_tts_body);
    free(c->persona);
    cJSON_Delete((cJSON *)c->root);
    memset(c, 0, sizeof(*c));
}
