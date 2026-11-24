#define _POSIX_C_SOURCE 200809L

#include "cli_config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    int v;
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
    int v;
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
                                       "max_tokens", "allow_http", "extra_headers", "extra_body", "anthropic", "openai",
                                       NULL};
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
            c->headers[i][p->cfg.extra_header_count].secret = false;
            p->cfg.extra_header_count++;
        }
        p->cfg.extra_headers = c->headers[i];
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

int cli_config_load(cli_config_t *c, const char *path, char *err, size_t errcap)
{
    static const char *const keys[] = {"total_deadline_ms", "min_attempt_ms", "breaker_threshold", "breaker_cooldown_ms",
                                       "persona_file", "providers", "context", NULL};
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
    if (!cJSON_IsArray(provs) || cJSON_GetArraySize(provs) < 1 || cJSON_GetArraySize(provs) > (int)CPH_MAX_PROVIDERS) {
        return fail(err, errcap, "\"providers\" must be an array of 1..%u providers", (unsigned)CPH_MAX_PROVIDERS);
    }
    cJSON_ArrayForEach(p, provs)
    {
        if (load_provider(c, c->provider_count, p, err, errcap)) {
            return -1;
        }
        c->provider_count++;
    }
    return load_context(c, cJSON_GetObjectItemCaseSensitive(root, "context"), err, errcap);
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
    free(c->persona);
    cJSON_Delete((cJSON *)c->root);
    memset(c, 0, sizeof(*c));
}
