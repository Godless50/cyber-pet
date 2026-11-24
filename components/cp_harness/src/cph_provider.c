#include <string.h>

#include "cph_internal.h"
#include "cph_provider.h"

void cph_provider_cfg_defaults(cph_provider_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CPH_CFG_MAGIC;
    cfg->name = "";
    cfg->base_url = "";
    cfg->model = "";
    cfg->api_key = "";
    cfg->timeout_ms = 4500;
    cfg->max_attempts = 2;
    cfg->max_tokens = 2048;
    cfg->allow_http = false;
    cfg->extra_headers = NULL;
    cfg->extra_header_count = 0;
    cfg->extra_body_json = NULL;
    /* Anthropic: values per the claude-api skill (see components/cp_harness/README.md). */
    cfg->anthropic.api_version = "2026-10-21";
    cfg->anthropic.effort = "low";
    cfg->anthropic.thinking = CPH_THINKING_OMIT;
    cfg->anthropic.cache = CPH_CACHE_5M;
    cfg->anthropic.structured_output = true;
    cfg->anthropic.beta = NULL;
    /* OpenAI-compatible: OpenAI Chat Completions shape; provider specifics are [НЕ ПРОВЕРЕНО]. */
    cfg->openai.path = "/chat/completions";
    cfg->openai.auth_header = "Authorization";
    cfg->openai.auth_prefix = "Bearer ";
    cfg->openai.response_format = CPH_RF_JSON_OBJECT;
    cfg->openai.max_tokens_field = "max_tokens";
    cfg->openai.stream_include_usage = false;
    cfg->stream = true;
    cfg->stall_timeout_ms = 3000;
}

const char *cph_outcome_name(cph_outcome_t o)
{
    switch (o) {
    case CPH_OUT_OK: return "ok";
    case CPH_OUT_INVALID_CONTRACT: return "invalid_contract";
    case CPH_OUT_PROTOCOL: return "protocol";
    case CPH_OUT_TRUNCATED: return "truncated";
    case CPH_OUT_RESP_OVERFLOW: return "resp_overflow";
    case CPH_OUT_TIMEOUT: return "timeout";
    case CPH_OUT_NETWORK: return "network";
    case CPH_OUT_HTTP_AUTH: return "http_auth";
    case CPH_OUT_HTTP_REQUEST: return "http_request";
    case CPH_OUT_HTTP_RATE_LIMIT: return "http_rate_limit";
    case CPH_OUT_HTTP_SERVER: return "http_server";
    case CPH_OUT_REFUSED: return "refused";
    case CPH_OUT_BUILD_ERROR: return "build_error";
    case CPH_OUT_SKIPPED_BREAKER: return "skipped_breaker";
    case CPH_OUT_SKIPPED_DEADLINE: return "skipped_deadline";
    case CPH_OUT_COUNT: break;
    }
    return "unknown";
}

const cph_adapter_t *cph_adapter_find(const char *id)
{
    if (id == NULL) {
        return NULL;
    }
    if (strcmp(id, cph_adapter_anthropic.id) == 0) {
        return &cph_adapter_anthropic;
    }
    if (strcmp(id, cph_adapter_openai_compat.id) == 0) {
        return &cph_adapter_openai_compat;
    }
    return NULL;
}

/* Printable ASCII (0x20..0x7E), no CR/LF; spaces allowed only when allow_space. */
static bool header_safe(const char *s, bool allow_space, size_t max_len)
{
    size_t i, n;
    if (s == NULL) {
        return false;
    }
    n = strlen(s);
    if (n > max_len) {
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

static bool token_safe(const char *s)
{
    size_t i, n;
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    n = strlen(s);
    if (n > 64) {
        return false;
    }
    for (i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                  c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool non_empty(const char *s)
{
    return s != NULL && s[0] != '\0';
}

cph_status_t cph_provider_validate(const cph_provider_t *p)
{
    const cph_provider_cfg_t *c;
    size_t i;
    if (p == NULL || p->cfg.magic != CPH_CFG_MAGIC) {
        return CPH_ERR_ARG;
    }
    c = &p->cfg;
    if (p->adapter == NULL || p->adapter->build_request == NULL || p->adapter->parse_response == NULL ||
        (c->stream && p->adapter->stream_event == NULL) || (c->stream && (c->stall_timeout_ms < 100 ||
                                                                          c->stall_timeout_ms > 120000))) {
        return CPH_ERR_CONFIG;
    }
    if (!non_empty(c->name) || !non_empty(c->model) || !header_safe(c->model, false, 128) ||
        !non_empty(c->base_url) || !header_safe(c->base_url, false, 200)) {
        return CPH_ERR_CONFIG;
    }
    if (strncmp(c->base_url, "https://", 8) != 0 && !(c->allow_http && strncmp(c->base_url, "http://", 7) == 0)) {
        return CPH_ERR_CONFIG;
    }
    if (c->api_key == NULL || !header_safe(c->api_key, false, 400)) {
        return CPH_ERR_CONFIG;
    }
    if (c->timeout_ms < 100 || c->timeout_ms > 120000 || c->max_attempts < 1 || c->max_attempts > 4 ||
        c->max_tokens < 16 || c->max_tokens > 128000) {
        return CPH_ERR_CONFIG;
    }
    if (c->extra_header_count > CPH_MAX_EXTRA_HEADERS || (c->extra_header_count > 0 && c->extra_headers == NULL)) {
        return CPH_ERR_CONFIG;
    }
    for (i = 0; i < c->extra_header_count; i++) {
        if (!token_safe(c->extra_headers[i].name) || !header_safe(c->extra_headers[i].value, true, 400)) {
            return CPH_ERR_CONFIG;
        }
    }
    if (c->extra_body_json != NULL && c->extra_body_json[0] != '\0') {
        bool too_complex;
        cJSON *x;
        if (strlen(c->extra_body_json) > 4096) {
            return CPH_ERR_CONFIG;
        }
        x = cph_json_parse_limited(c->extra_body_json, strlen(c->extra_body_json), &too_complex);
        if (!cJSON_IsObject(x)) {
            cJSON_Delete(x);
            return CPH_ERR_CONFIG;
        }
        cJSON_Delete(x);
    }
    if (p->adapter == &cph_adapter_anthropic) {
        if (!token_safe(c->anthropic.api_version) ||
            (c->anthropic.effort != NULL && c->anthropic.effort[0] != '\0' && !token_safe(c->anthropic.effort)) ||
            (c->anthropic.beta != NULL && c->anthropic.beta[0] != '\0' && !header_safe(c->anthropic.beta, false, 200)) ||
            (unsigned)c->anthropic.thinking > (unsigned)CPH_THINKING_DISABLED ||
            (unsigned)c->anthropic.cache > (unsigned)CPH_CACHE_1H) {
            return CPH_ERR_CONFIG;
        }
    } else if (p->adapter == &cph_adapter_openai_compat) {
        if (!non_empty(c->openai.path) || c->openai.path[0] != '/' || !header_safe(c->openai.path, false, 100) ||
            !token_safe(c->openai.auth_header) || c->openai.auth_prefix == NULL ||
            !header_safe(c->openai.auth_prefix, true, 32) || c->openai.max_tokens_field == NULL ||
            (c->openai.max_tokens_field[0] != '\0' && !token_safe(c->openai.max_tokens_field)) ||
            (unsigned)c->openai.response_format > (unsigned)CPH_RF_JSON_SCHEMA) {
            return CPH_ERR_CONFIG;
        }
    }
    return CPH_OK;
}
