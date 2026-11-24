/*
 * Provider adapters behind one vtable. An adapter turns the prompt parts into an HTTP request (URL,
 * headers, JSON body) and the HTTP response into (contract text, usage, outcome class). A provider
 * instance = adapter + cph_provider_cfg_t.
 *
 * Built-in adapters:
 *   cph_adapter_anthropic      - Anthropic Messages API (POST {base_url}/v1/messages)
 *   cph_adapter_openai_compat  - OpenAI-compatible Chat Completions (POST {base_url}{path}, path default
 *                                "/chat/completions"): DeepSeek, OpenAI, Yandex OpenAI-compatible
 *                                endpoint, OpenRouter-like gateways, local servers.
 *
 * API keys: taken from cfg->api_key, written only into the auth header value buffer of cph_request_t
 * (marked secret). The harness wipes that buffer right after the transport call. Keys never enter the
 * body, URLs, error strings or logs; provider error messages are redacted against the key.
 */
#ifndef CPH_PROVIDER_H
#define CPH_PROVIDER_H

#include "cph_prompt.h"
#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Anthropic options ---- */

typedef enum {
    CPH_THINKING_OMIT = 0,  /* do not send `thinking` (model default; adaptive on Haiku 5.5) */
    CPH_THINKING_ADAPTIVE,  /* "thinking": {"type": "adaptive"} */
    CPH_THINKING_DISABLED   /* "thinking": {"type": "disabled"} (Haiku 5.5: only at effort <= high) */
} cph_thinking_mode_t;

typedef enum {
    CPH_CACHE_OFF = 0,  /* no cache_control */
    CPH_CACHE_5M,       /* {"type": "ephemeral"} on the static system block */
    CPH_CACHE_1H        /* {"type": "ephemeral", "ttl": "1h"} */
} cph_cache_mode_t;

typedef struct {
    const char *api_version;     /* anthropic-version header, default "2026-10-21" */
    const char *effort;          /* output_config.effort, default "low"; NULL or "" = not sent */
    cph_thinking_mode_t thinking;/* default CPH_THINKING_OMIT */
    cph_cache_mode_t cache;      /* default CPH_CACHE_5M */
    bool structured_output;      /* output_config.format json_schema, default true */
    const char *beta;            /* anthropic-beta header value, default NULL (not sent) */
} cph_anthropic_opts_t;

/* ---- OpenAI-compatible options ---- */

typedef enum {
    CPH_RF_OFF = 0,        /* no response_format: rely on the prompt + validator */
    CPH_RF_JSON_OBJECT,    /* "response_format": {"type": "json_object"} */
    CPH_RF_JSON_SCHEMA     /* "response_format": {"type": "json_schema", "json_schema": {name, strict, schema}} */
} cph_response_format_t;

typedef struct {
    const char *path;             /* default "/chat/completions" */
    const char *auth_header;      /* default "Authorization" */
    const char *auth_prefix;      /* default "Bearer " (written before the key, may be "") */
    cph_response_format_t response_format; /* default CPH_RF_JSON_OBJECT */
    const char *max_tokens_field; /* default "max_tokens"; e.g. "max_completion_tokens"; "" = not sent */
    bool stream_include_usage;    /* streaming: "stream_options": {"include_usage": true}, default false
                                     [НЕ ПРОВЕРЕНО per provider] */
} cph_openai_opts_t;

/* ---- Provider configuration ---- */

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const char *name;     /* for logs / results, e.g. "claude", "deepseek" */
    const char *base_url; /* e.g. "https://api.anthropic.com", no trailing path for anthropic */
    const char *model;
    const char *api_key;  /* may be "" for keyless local servers (then no auth header is sent) */
    uint32_t timeout_ms;  /* per attempt, default 4500 */
    uint8_t max_attempts; /* attempts on this provider for retryable outcomes, default 2 */
    uint32_t max_tokens;  /* default 2048 */
    bool allow_http;      /* permit http:// base_url (local servers only), default false */
    const cph_header_t *extra_headers; /* static extra headers, may be NULL */
    size_t extra_header_count;         /* <= CPH_MAX_EXTRA_HEADERS */
    const char *extra_body_json; /* JSON object text; its members are merged into the top-level request
                                    object (overriding built-in fields of the same name). NULL = none */
    cph_anthropic_opts_t anthropic;
    cph_openai_opts_t openai;
    /* Streaming (SSE) for cph_harness_ask_stream; cph_harness_ask never streams. */
    bool stream;              /* default true; false = buffered request even in ask_stream */
    uint32_t stall_timeout_ms;/* abort a stream that delivers nothing for this long, default 3000 */
} cph_provider_cfg_t;

/* Defaults for everything; the caller sets name, base_url, model, api_key. */
void cph_provider_cfg_defaults(cph_provider_cfg_t *cfg);

/* ---- Request / response plumbing between adapter and harness ---- */

typedef struct {
    const char *static_prompt;  /* NUL-terminated */
    const char *dynamic_prompt; /* NUL-terminated */
    const cph_history_t *history;
    const char *user_text;      /* NUL-terminated, valid UTF-8 */
    const char *people_block;   /* untrusted data block for the user turn (cph_build_people_block), NULL/"" = none */
} cph_prompt_parts_t;

typedef struct {
    char *url;
    size_t url_cap;
    cph_header_t headers[CPH_MAX_HEADERS];
    size_t header_count;
    char *auth_value; /* secret; wiped by the harness after the call */
    size_t auth_cap;
    char *body;
    size_t body_cap;
    size_t body_len;
    char *scratch; /* adapter scratch (e.g. concatenated system prompt) */
    size_t scratch_cap;
    bool stream;   /* set by the harness before build_request: ask for an SSE response */
    const char *previous_text; /* TTS: text spoken just before this request (prosody continuity), or NULL */
    char *scratch2;            /* adapter scratch for "people block + user text" (OpenAI-compatible) */
    size_t scratch2_cap;
} cph_request_t;

/* Outcome of one attempt (classification policy is in cph_harness.h). */
typedef enum {
    CPH_OUT_OK = 0,
    CPH_OUT_INVALID_CONTRACT, /* model text failed contract validation (I1..I3) */
    CPH_OUT_PROTOCOL,         /* 2xx but the provider envelope is unexpected / unparseable */
    CPH_OUT_TRUNCATED,        /* output cut by max_tokens (stop_reason max_tokens / finish_reason length) */
    CPH_OUT_RESP_OVERFLOW,    /* response larger than the response buffer */
    CPH_OUT_TIMEOUT,
    CPH_OUT_NETWORK,          /* connect / TLS / IO / transport resource errors */
    CPH_OUT_HTTP_AUTH,        /* 401, 403 */
    CPH_OUT_HTTP_REQUEST,     /* other 4xx (400, 404, 413, ...) and unexpected 1xx/3xx */
    CPH_OUT_HTTP_RATE_LIMIT,  /* 429 */
    CPH_OUT_HTTP_SERVER,      /* 5xx incl. 529 overloaded, 408 */
    CPH_OUT_REFUSED,          /* stop_reason refusal / finish_reason content_filter / message.refusal */
    CPH_OUT_BUILD_ERROR,      /* request could not be built (buffer too small, bad extra_body_json) */
    CPH_OUT_SKIPPED_BREAKER,  /* provider skipped: circuit breaker open */
    CPH_OUT_SKIPPED_DEADLINE, /* not attempted: total deadline exhausted */
    CPH_OUT_COUNT
} cph_outcome_t;

const char *cph_outcome_name(cph_outcome_t o);

typedef struct {
    cph_outcome_t outcome;
    char *text; /* caller-provided buffer for the extracted model text */
    size_t text_cap;
    size_t text_len;
    cph_usage_t usage;
    char error_type[48];     /* provider error type / refusal category, may be "" */
    char error_message[160]; /* provider error message, redacted against the key, may be "" */
} cph_parse_result_t;

/* What an adapter extracts from one SSE event of a streamed response. */
typedef struct {
    void (*on_text)(void *user, const char *text, size_t len); /* model text delta (the contract JSON) */
    void *user;
    bool done;          /* terminal event seen (message_stop / [DONE]) or a mid-stream error */
    bool got_stop;      /* stop_reason / finish_reason seen */
    cph_outcome_t outcome; /* from stop reason / error event: OK, TRUNCATED, REFUSED, PROTOCOL, HTTP_* */
    cph_usage_t usage;
    char error_type[48];
    char error_message[160];
    uint32_t events, pings, thinking_deltas, reasoning_deltas, ignored;
} cph_stream_out_t;

typedef struct cph_adapter {
    const char *id; /* "anthropic", "openai_compat" */
    /* Builds URL, headers and body into req. schema is the contract schema (cJSON *). */
    cph_status_t (*build_request)(const cph_provider_cfg_t *cfg, const cph_prompt_parts_t *parts,
                                  const void *schema, cph_request_t *req);
    /* Classifies an HTTP response (status != 0) and extracts the model text. Never fails hard. */
    void (*parse_response)(const cph_provider_cfg_t *cfg, int http_status, const char *body, size_t len,
                           cph_parse_result_t *out);
    /* Streaming: one dispatched SSE event of a 2xx streamed response (event name may be ""). */
    void (*stream_event)(const cph_provider_cfg_t *cfg, const char *event, const char *data, size_t len,
                         cph_stream_out_t *out);
} cph_adapter_t;

extern const cph_adapter_t cph_adapter_anthropic;
extern const cph_adapter_t cph_adapter_openai_compat;

/* Looks an adapter up by id ("anthropic", "openai_compat"); NULL if unknown. */
const cph_adapter_t *cph_adapter_find(const char *id);

typedef struct {
    const cph_adapter_t *adapter;
    cph_provider_cfg_t cfg;
} cph_provider_t;

/*
 * Validates a provider configuration (used by cph_harness_init): adapter set, name/model non-empty,
 * base_url https:// (or http:// with allow_http), key and header values printable ASCII without CR/LF,
 * extra_body_json a JSON object within the complexity limits, timeouts / attempts / max_tokens in range.
 */
cph_status_t cph_provider_validate(const cph_provider_t *p);

#ifdef __cplusplus
}
#endif

#endif
