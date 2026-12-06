/*
 * Speech-to-text over HTTPS (pre-recorded REST request), provider-agnostic: cph_stt_adapter_t vtable +
 * cph_stt_cfg_t. Built-in adapter: cph_stt_deepgram (POST {base_url}/v1/listen?model=...&language=...).
 *
 * The recorded audio is streamed into the request body from a cph_audio_source_t (it need not sit in
 * one buffer), optionally behind a generated 44-byte WAV header (default: WAV container, so the server
 * detects the format from the bytes). Model fallback chain: models[0] -> models[1] -> ... with the same
 * outcome classes, per-attempt timeout and total deadline as the LLM chain:
 *   OK (transcript, possibly empty)  -> done
 *   NETWORK / HTTP_SERVER / PROTOCOL -> retry the same model (max_attempts), then the next model
 *   TIMEOUT / RESP_OVERFLOW / HTTP_REQUEST / HTTP_RATE_LIMIT -> next model
 *   HTTP_AUTH                        -> stop (all models share the key)
 *   BUILD_ERROR                      -> stop (configuration)
 * Lower-latency live recognition over WebSocket is in cph_stt_stream.h; this REST path is its fallback.
 */
#ifndef CPH_STT_H
#define CPH_STT_H

#include "cph_audio.h"
#include "cph_provider.h"
#include "cph_transport.h"
#include "cph_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_SPEECH_MAX_MODELS 3u
#define CPH_TRANSCRIPT_MAX_BYTES 1024u
#define CPH_STT_RESP_BYTES 16384u
#define CPH_SPEECH_MAX_ATTEMPTS 8u

typedef enum {
    CPH_STT_CONTAINER_WAV = 0, /* 44-byte RIFF header + PCM (default) */
    CPH_STT_CONTAINER_RAW = 1  /* bare PCM, format described by query parameters [НЕ ПРОВЕРЕНО for REST] */
} cph_stt_container_t;

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const char *name;
    const char *base_url;    /* default "https://api.deepgram.com" */
    const char *api_key;
    const char *auth_scheme; /* Authorization: "<scheme> <key>", default "Token" */
    const char *models[CPH_SPEECH_MAX_MODELS]; /* default "nova-3", "nova-2" */
    size_t model_count;
    const char *language;    /* BCP-47, default "ru" */
    cph_pcm_format_t format; /* default 16 kHz mono PCM16 */
    cph_stt_container_t container;
    const char *content_type; /* default "application/octet-stream" (what the official SDK sends) */
    bool smart_format;        /* default true */
    bool punctuate;           /* default true */
    const char *extra_query;  /* appended verbatim after '&', e.g. "numerals=true"; "" = none */
    uint32_t timeout_ms;      /* per attempt, default 6000 */
    uint8_t max_attempts;     /* per model, default 1 */
    bool allow_http;
} cph_stt_cfg_t;

void cph_stt_cfg_defaults(cph_stt_cfg_t *cfg);

typedef struct {
    cph_outcome_t outcome;
    char *text; /* caller buffer */
    size_t text_cap;
    size_t text_len;
    bool clipped;
    uint16_t confidence_permille;
    uint32_t audio_ms;
    char error_type[48];
    char error_message[160]; /* redacted against the key */
} cph_stt_parse_t;

typedef struct {
    const char *id;
    cph_status_t (*build_request)(const cph_stt_cfg_t *cfg, size_t model_index, cph_request_t *req);
    void (*parse_response)(const cph_stt_cfg_t *cfg, int http_status, const char *body, size_t len,
                           cph_stt_parse_t *out);
} cph_stt_adapter_t;

extern const cph_stt_adapter_t cph_stt_deepgram;
const cph_stt_adapter_t *cph_stt_adapter_find(const char *id);

typedef struct {
    uint8_t model_index;
    cph_outcome_t outcome;
    uint32_t latency_ms;
    int http_status;
    char error_type[48];
} cph_speech_attempt_t;

typedef struct {
    cph_outcome_t outcome;      /* OK when a transcript (possibly empty) was obtained */
    char text[CPH_TRANSCRIPT_MAX_BYTES + 1]; /* valid UTF-8, control chars replaced, trimmed */
    size_t text_len;
    bool clipped;
    uint16_t confidence_permille;
    uint32_t audio_ms;          /* duration reported by the provider */
    int model_index;            /* -1 if none answered */
    const char *model;
    cph_speech_attempt_t attempts[CPH_SPEECH_MAX_ATTEMPTS];
    uint8_t attempt_count;
    uint32_t total_ms;
} cph_stt_result_t;

typedef struct {
    const cph_stt_adapter_t *adapter;
    cph_stt_cfg_t cfg;
    cph_transport_t transport;
    cph_clock_t clock;
    uint32_t deadline_ms;    /* whole chain, default 7000 */
    uint32_t min_attempt_ms; /* default 500 */
    char url[512];
    char auth[512];
    char resp[CPH_STT_RESP_BYTES];
    char text[CPH_TRANSCRIPT_MAX_BYTES + 1];
    cph_request_t req;
    /* body pull state */
    uint8_t wav_hdr[CPH_WAV_HEADER_BYTES];
    size_t hdr_len, hdr_pos, sent;
    const cph_audio_source_t *src;
    bool initialised;
} cph_stt_t;

/* Validates the configuration (URL scheme, key/header characters, models, format). */
cph_status_t cph_stt_init(cph_stt_t *s, const cph_stt_adapter_t *adapter, const cph_stt_cfg_t *cfg,
                          cph_transport_t transport, cph_clock_t clock, uint32_t deadline_ms);
/* Runs the model chain. CPH_OK for every provider outcome (see out->outcome); errors for bad args /
 * empty or oversize audio (> 30 min) only. */
cph_status_t cph_stt_transcribe(cph_stt_t *s, const cph_audio_source_t *audio, cph_stt_result_t *out);
/* Builds the request of model `index` for inspection (cph_cli); secret headers must be printed
 * redacted, then call cph_stt_wipe_secrets(). */
cph_status_t cph_stt_build_request(cph_stt_t *s, size_t index, size_t audio_bytes, const cph_request_t **out);
void cph_stt_wipe_secrets(cph_stt_t *s);

/* Shared helpers for speech adapters. */
/* Percent-encodes `v` (RFC 3986 unreserved chars kept) onto b; false if it does not fit. */
bool cph_url_append_encoded(char *dst, size_t cap, size_t *len, const char *v);
/* Cleans a provider transcript into dst: valid UTF-8 required (false otherwise), control chars -> ' ',
 * trimmed, clipped at a code point boundary (*clipped). */
bool cph_clean_transcript(const char *src, char *dst, size_t cap, size_t *out_len, bool *clipped);

#ifdef __cplusplus
}
#endif

#endif
