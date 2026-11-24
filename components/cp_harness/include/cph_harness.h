/*
 * CyberPet AI Harness orchestrator: recognised user text + context -> validated cph_reply_t, or a
 * canned local phrase id when the cloud cannot answer in time (spec 3.4, 9.3, 9.4).
 *
 * Per ask:
 *   - builds the dynamic context once, then walks the provider chain in order;
 *   - per attempt: timeout = min(provider timeout, time left until the total deadline);
 *   - outcome policy (spec 9.4; [ПРЕДЛОЖЕНИЕ] where the spec is silent):
 *       outcome            retry same provider   next provider   counts for breaker
 *       OK                 -                     -               resets
 *       INVALID_CONTRACT   yes (max_attempts)    yes             yes
 *       PROTOCOL           yes                   yes             yes
 *       NETWORK            yes                   yes             yes
 *       HTTP_SERVER        yes                   yes             yes
 *       TRUNCATED          no                    yes             yes
 *       RESP_OVERFLOW      no                    yes             yes
 *       TIMEOUT            no                    yes             yes
 *       HTTP_AUTH          no                    yes             yes
 *       HTTP_REQUEST       no                    yes             yes
 *       HTTP_RATE_LIMIT    no                    yes             yes (+ skip for Retry-After)
 *       REFUSED            no                    yes             no
 *       BUILD_ERROR        no                    yes             no
 *   - when every provider failed or the deadline is exhausted: CPH_SRC_CANNED with a phrase id;
 *   - circuit breaker: after breaker_threshold consecutive failed attempts a provider is skipped for
 *     breaker_cooldown_ms; after the cool-down one attempt is allowed (half-open), a failure re-opens it.
 *     A 429 with Retry-After also skips the provider for min(Retry-After, 60 s).
 *   - history is updated only with successfully validated turns.
 *
 * Memory: everything lives in the cph_harness_t struct (caller-allocated, ~7 KB) and one caller-provided
 * workspace (cph_harness_workspace_size(), default ~75 KB). cJSON allocates a temporary DOM from the
 * heap during build/parse, bounded by cph_json_heap_bound(); every DOM is freed before ask returns.
 * Not thread-safe: one harness instance per task.
 */
#ifndef CPH_HARNESS_H
#define CPH_HARNESS_H

#include "cph_contract.h"
#include "cph_prompt.h"
#include "cph_provider.h"
#include "cph_speech_stream.h"
#include "cph_sse.h"
#include "cph_transport.h"
#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CPH_SRC_LLM = 0,   /* reply came from a provider and passed validation */
    CPH_SRC_CANNED = 1 /* play a recorded local phrase (canned_phrase), reply holds matching mood/sfx */
} cph_source_t;

/* Recorded local phrases [ПРЕДЛОЖЕНИЕ]: the caller maps ids to audio files in flash. */
typedef enum {
    CPH_CANNED_NONE = 0,
    CPH_CANNED_NO_CONNECTION, /* network / timeouts / breaker: "Ой, связь куда-то убежала..." */
    CPH_CANNED_TOO_SLOW,      /* total deadline exhausted while providers were still being tried */
    CPH_CANNED_CONFUSED,      /* invalid / truncated answers: "Хм, мысль убежала, повтори?" */
    CPH_CANNED_DODGE,         /* refusal: playful topic change */
    CPH_CANNED_BUSY,          /* 429 / 5xx: "Мои мозги сейчас заняты..." */
    CPH_CANNED_BROKEN,        /* auth / request / build errors (configuration): "Что-то со мной не так" */
    CPH_CANNED_NOT_HEARD,     /* dialogue turn: STT failed or the transcript is empty: "Не расслышал..." */
    CPH_CANNED_NO_VOICE       /* dialogue turn: TTS failed before any audio (reply mood / motions still valid) */
} cph_canned_phrase_t;

const char *cph_canned_name(cph_canned_phrase_t p);
/* Fills *r with the empty-speech reply (mood, eye colour, sfx) that accompanies a canned phrase. */
void cph_canned_reply(cph_canned_phrase_t p, cph_reply_t *r);

typedef struct {
    uint8_t provider_index;
    cph_outcome_t outcome;
    uint32_t latency_ms; /* harness clock, request built -> response classified */
    int http_status;
    cph_usage_t usage;
    uint32_t repairs;    /* contract repairs (OK attempts) */
    uint8_t steps_dropped;
    cph_contract_result_t contract; /* for INVALID_CONTRACT */
    char error_type[48];
    /* streaming (cph_harness_ask_stream) */
    bool streamed;        /* SSE request */
    uint32_t ttft_ms;     /* request sent -> first model text delta (0 = none) */
    uint32_t ttfs_ms;     /* request sent -> first speech segment delivered (0 = none) */
    uint16_t segments;    /* speech segments delivered during this attempt */
    uint32_t consumer_ms; /* time spent in on_segment (excluded from latency_ms, timeouts and stall) */
} cph_attempt_t;

typedef struct {
    cph_source_t source;
    int provider_index;          /* -1 for canned */
    const char *provider_name;   /* points into the provider config, "" for canned */
    cph_reply_t reply;           /* valid for both sources (canned: mood/sfx/eyes only, empty speech) */
    cph_canned_phrase_t canned_phrase;
    cph_attempt_t attempts[CPH_MAX_ATTEMPTS];
    uint8_t attempt_count;
    uint32_t total_ms;
    cph_usage_t usage;           /* of the answering attempt */
    /* streaming (cph_harness_ask_stream) */
    bool partial;                /* speech was delivered, then the attempt failed: reply holds only the
                                    spoken speech (default mood, no motions); not stored in history */
    bool speech_mismatch;        /* complete document disagreed with the incremental speech */
    uint16_t segments;           /* speech segments delivered in total */
    uint32_t first_segment_ms;   /* ask start -> first segment (0 = none) */
    uint8_t memory_facts_dropped;/* facts that did not fit the people block */
} cph_result_t;

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const cph_provider_t *providers; /* copied into the harness */
    size_t provider_count;           /* 1..CPH_MAX_PROVIDERS */
    cph_transport_t transport;
    cph_clock_t clock;
    uint32_t total_deadline_ms;   /* default 8000 */
    uint32_t min_attempt_ms;      /* do not start an attempt with less time left, default 700 */
    uint8_t breaker_threshold;    /* default 3 */
    uint32_t breaker_cooldown_ms; /* default 30000 */
    const char *persona;          /* NULL -> cph_default_persona() */
    cph_contract_limits_t limits;
    size_t history_budget_bytes;  /* 0 -> 3072 */
    size_t history_max_pairs;     /* 0 -> 6 */
    size_t request_buf_bytes;     /* default 32768 */
    size_t response_buf_bytes;    /* default 16384 */
    void *workspace;              /* caller-provided, >= cph_harness_workspace_size(cfg) bytes */
    size_t workspace_bytes;
} cph_harness_config_t;

void cph_harness_config_defaults(cph_harness_config_t *cfg);
size_t cph_harness_workspace_size(const cph_harness_config_t *cfg);
/* Upper bound of cJSON heap bytes requested at any moment during one ask (measured by host tests). */
size_t cph_json_heap_bound(const cph_harness_config_t *cfg);

typedef struct {
    uint8_t consecutive_failures;
    bool open;
    uint32_t open_until_ms;
} cph_breaker_t;

typedef struct cph_harness_s {
    cph_harness_config_t cfg;
    cph_provider_t providers[CPH_MAX_PROVIDERS];
    cph_breaker_t breakers[CPH_MAX_PROVIDERS];
    cph_history_t history;
    /* workspace carve-out */
    char *static_prompt;
    size_t static_len;
    char *dynamic_prompt;
    char *user_text;
    char *people;        /* untrusted data block of the current ask */
    char *user_combined; /* scratch2 for adapters */
    size_t facts_dropped;
    bool ctx_lifted, ctx_inhibited; /* robot state of the current ask (action gating) */
    cph_context_t null_ctx; /* internal: the fail-closed context used when the caller passes NULL */
    uint32_t call_deadline_at; /* absolute cap for asks (cph_harness_set_deadline), 0 = none */
    cph_reply_t hist_reply;    /* internal scratch of cph_harness_history_replace_last (kept off the stack) */
    char *url;
    char *auth;
    char *req_body;
    char *resp_body;
    char *text;
    cph_request_t req;
    bool initialised;
} cph_harness_t;

/*
 * ---- Streaming ask (SSE) ----
 * cph_harness_ask_stream streams the answer of providers with cfg.stream (others use the buffered
 * request) and delivers `speech_ru` sentence by sentence through on_segment WHILE the document is
 * still being generated. Safety rules:
 *   - mood, eye colour, sfx and motions are only returned (in *out) after the whole document passed
 *     the contract validator;
 *   - an attempt that delivered at least one segment is COMMITTED: no retry and no fallback provider
 *     may replace it (the robot must not say two different answers). If it then fails (stream dies,
 *     stall, invalid / truncated / refused document, or the document disagrees with the incremental
 *     speech) the result is `partial`: reply.speech = what was spoken, neutral mood, no motions; the turn
 *     IS stored in the history as what the robot said: canonical reply JSON + "interrupted": true;
 *   - before the first segment the normal retry -> next provider -> canned chain applies within the
 *     same total deadline;
 *   - on success the concatenation of all delivered segments equals reply.speech (the tail that was
 *     held back during streaming is delivered after validation).
 * on_segment runs inside the transport callback (network task); see cph_dialog.h for how TTS is driven
 * from it. Return false to stop receiving segments (the answer is still completed and validated).
 * Time bounds: provider timeout_ms / stall_timeout_ms / total_deadline_ms bound the PROVIDER (network
 * and parsing): time spent inside on_segment is excluded from the transport's deadline and stall clock
 * (cph_http1, curl transport) and from attempt latency, so a slow consumer never turns a healthy
 * provider into a timeout or a breaker failure. Before the first segment no consumer time exists, so
 * the retry / fallback chain sees exactly the provider's time. The consumer bounds itself (TTS deadline,
 * dialogue turn deadline). ctx NULL: robot state unknown -> treated as motion inhibited (no motions).
 */
#define CPH_STREAM_CB_MAGIC 0x53434233u
typedef struct {
    uint32_t magic; /* cph_stream_callbacks_init() is mandatory */
    bool (*on_segment)(void *user, const char *text, size_t len, uint32_t index);
    void *user;
    cph_segmenter_cfg_t segmenter;
    /* optional: called while the LLM stream is quiet (transport on_idle), e.g. to drain TTS audio; its
     * time is consumer time like on_segment's. NULL = none. Zero the whole struct before filling it. */
    void (*on_idle)(void *user);
} cph_stream_callbacks_t;

/* Per-call streaming state (~20 KB, caller-allocated; may live in PSRAM). */
typedef struct {
    cph_sse_t sse;
    cph_jscan_t scan;
    cph_segmenter_t seg;
    cph_stream_out_t sout;
    struct cph_harness_s *h;
    const cph_stream_callbacks_t *cb;
    cph_attempt_t *attempt;
    cph_result_t *result;
    uint32_t t0;
    uint32_t ask_start;
    size_t text_len;
    size_t text_cap;
    bool text_overflow;
    bool committed;
    bool user_stopped;
    uint32_t cb_ms;      /* time spent inside on_segment during the current attempt */
    char spoken[CPH_SPEECH_MAX_BYTES + 1];
    size_t spoken_len;
} cph_stream_state_t;

/* Validates the configuration (providers via cph_provider_validate) and builds the static prompt. */
cph_status_t cph_harness_init(cph_harness_t *h, const cph_harness_config_t *cfg);

/*
 * Asks the chain. Returns CPH_OK with *out filled (source LLM or CANNED) for every runtime failure of
 * the providers; returns an error only for bad arguments / bad user text (CPH_ERR_INPUT: empty, longer
 * than CPH_USER_TEXT_MAX_BYTES, invalid UTF-8, NUL byte).
 */
cph_status_t cph_harness_ask(cph_harness_t *h, const cph_context_t *ctx, const char *user_text, size_t len,
                             cph_result_t *out);

/* Streaming variant (see above). Same return contract as cph_harness_ask. */
cph_status_t cph_harness_ask_stream(cph_harness_t *h, cph_stream_state_t *st, const cph_context_t *ctx,
                                    const char *user_text, size_t len, const cph_stream_callbacks_t *cb,
                                    cph_result_t *out);

void cph_harness_history_clear(cph_harness_t *h);
/* Mandatory before filling a cph_stream_callbacks_t (zeroes it, segmenter defaults, sets the guard). */
void cph_stream_callbacks_init(cph_stream_callbacks_t *cb);
/* Absolute cap (clock value) for the following asks, consumer time INCLUDED (the turn cap of the
 * dialogue): no attempt starts after it, every attempt's transport ends by it. 0 = none. Consumer time is
 * still excluded from the provider's timeout / breaker accounting. */
void cph_harness_set_deadline(cph_harness_t *h, uint32_t at);
/* Replaces the newest history turn's assistant text by what was actually voiced (marked
 * "interrupted": true) - used when the audio of a reply was cut / skipped. */
bool cph_harness_history_replace_last(cph_harness_t *h, const char *spoken, size_t len);
const cph_history_t *cph_harness_history(const cph_harness_t *h);

/*
 * Builds (but does not send) the request for provider `index`, for inspection (`cph_cli dump-request`).
 * *out points into the harness workspace and stays valid until the next call. Header values marked
 * secret contain the key: print them redacted and call cph_harness_wipe_secrets() afterwards.
 */
cph_status_t cph_harness_build_request(cph_harness_t *h, size_t index, const cph_context_t *ctx,
                                       const char *user_text, size_t len, const cph_request_t **out);
/* The same for the request cph_harness_ask_stream sends (streaming body when the provider has
 * cfg.stream, otherwise the buffered one). */
cph_status_t cph_harness_build_stream_request(cph_harness_t *h, size_t index, const cph_context_t *ctx,
                                              const char *user_text, size_t len, const cph_request_t **out);
void cph_harness_wipe_secrets(cph_harness_t *h);

#ifdef __cplusplus
}
#endif

#endif
