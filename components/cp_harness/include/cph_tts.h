/*
 * Text-to-speech over HTTPS with streamed audio, provider-agnostic: cph_tts_adapter_t + cph_tts_cfg_t.
 * Built-in adapter: cph_tts_elevenlabs (POST {base_url}/v1/text-to-speech/{voice_id}/stream
 * ?output_format=pcm_16000, JSON body). Audio is passed to the sink as it arrives (whole sample frames;
 * a sample split across network chunks is re-assembled), never buffered whole.
 *
 * Model fallback chain (models[0] -> models[1] ...) applies only while no audio byte has reached the
 * sink: once the speaker has started, a failure ends the utterance (result.partial = true) - repeating
 * the start with another model would be worse than stopping.
 * Outcome policy as the STT chain (cph_stt.h).
 */
#ifndef CPH_TTS_H
#define CPH_TTS_H

#include "cph_audio.h"
#include "cph_provider.h"
#include "cph_stt.h"
#include "cph_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_TTS_TEXT_MAX_BYTES 2048u
#define CPH_TTS_BODY_BYTES 4096u
#define CPH_TTS_ERR_BYTES 4096u

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const char *name;
    const char *base_url;   /* default "https://api.elevenlabs.io" */
    const char *api_key;    /* sent as header `auth_header` */
    const char *auth_header;/* default "xi-api-key" */
    const char *voice_id;   /* required, from the provider's voice library */
    const char *models[CPH_SPEECH_MAX_MODELS]; /* default "eleven_flash_v2_5", "eleven_multilingual_v2" */
    size_t model_count;
    const char *output_format; /* default "pcm_16000" */
    cph_pcm_format_t format;   /* what output_format means for the sink, default 16 kHz mono PCM16 LE;
                                  frame size (channels * bits / 8) must be <= 8 bytes */
    const char *language_code; /* ISO 639-1, default "ru"; "" = not sent */
    const char *language_code_skip; /* not sent to models whose id contains this, default "multilingual_v2" */
    int16_t stability_pct;     /* voice_settings.stability * 100, -1 = not sent (voice default) */
    int16_t similarity_pct;    /* voice_settings.similarity_boost * 100, -1 = not sent */
    int16_t style_pct;         /* voice_settings.style * 100, -1 = not sent */
    int16_t speed_pct;         /* voice_settings.speed * 100, -1 = not sent */
    int8_t use_speaker_boost;  /* -1 = not sent, 0 / 1 */
    int8_t optimize_streaming_latency; /* query 0..4, -1 = not sent */
    const char *extra_query;   /* appended after '&', "" = none */
    const char *extra_body_json; /* merged into the JSON body, NULL = none */
    uint32_t timeout_ms;       /* per attempt (whole stream), default 15000 */
    uint8_t max_attempts;      /* per model, default 1 */
    uint16_t max_text_bytes;   /* default 1000, <= CPH_TTS_TEXT_MAX_BYTES */
    bool allow_http;
    bool send_previous_text;   /* per-segment synthesis: send "previous_text" (SDK field), default true */
} cph_tts_cfg_t;

void cph_tts_cfg_defaults(cph_tts_cfg_t *cfg);
void cph_tts_speechify_cfg_defaults(cph_tts_cfg_t *cfg);

typedef struct {
    const char *id;
    /* Builds URL, headers and JSON body (text is valid UTF-8, NUL-terminated). */
    cph_status_t (*build_request)(const cph_tts_cfg_t *cfg, size_t model_index, const char *text, cph_request_t *req);
    /* Classifies a non-2xx response; fills error fields. */
    void (*parse_error)(const cph_tts_cfg_t *cfg, int http_status, const char *body, size_t len, cph_outcome_t *outcome,
                        char *error_type, size_t type_cap, char *error_message, size_t msg_cap);
} cph_tts_adapter_t;

extern const cph_tts_adapter_t cph_tts_elevenlabs;
extern const cph_tts_adapter_t cph_tts_speechify;
const cph_tts_adapter_t *cph_tts_adapter_find(const char *id);

typedef struct {
    cph_outcome_t outcome; /* OK = stream finished cleanly */
    bool partial;          /* audio reached the sink, then the stream failed */
    size_t audio_bytes;    /* delivered to the sink */
    bool dropped_tail;     /* the stream ended inside a sample frame (incomplete frame dropped) */
    uint32_t ttfb_ms;      /* request start -> first audio byte at the sink (0 if none) */
    uint32_t first_audio_at; /* clock value of the first sink write (0 if none) */
    uint32_t total_ms;
    int model_index;
    const char *model;
    cph_speech_attempt_t attempts[CPH_SPEECH_MAX_ATTEMPTS];
    uint8_t attempt_count;
    char error_message[160];
} cph_tts_result_t;

typedef struct {
    const cph_tts_adapter_t *adapter;
    cph_tts_cfg_t cfg;
    cph_transport_t transport;
    cph_clock_t clock;
    uint32_t deadline_ms; /* whole chain until the stream ends, default 20000 */
    uint32_t first_byte_deadline_ms; /* no further model is tried after this, default 4000 */
    char url[512];
    char auth[512];
    char body[CPH_TTS_BODY_BYTES];
    char err[CPH_TTS_ERR_BYTES];
    char text[CPH_TTS_TEXT_MAX_BYTES + 1];
    cph_request_t req;
    /* streaming state */
    uint8_t carry[8];
    size_t carry_len;
    const cph_audio_sink_t *sink;
    cph_tts_result_t *res;
    uint32_t t_start;
    bool sink_failed;
    uint32_t abs_deadline_at; /* absolute cap (clock value, 0 = none): cph_tts_set_deadline */
    bool initialised;
} cph_tts_t;

cph_status_t cph_tts_init(cph_tts_t *t, const cph_tts_adapter_t *adapter, const cph_tts_cfg_t *cfg,
                          cph_transport_t transport, cph_clock_t clock, uint32_t deadline_ms);
/*
 * Synthesises `text` (valid UTF-8, no NUL, 1..max_text_bytes) and streams it into `sink`.
 * CPH_ERR_INPUT for bad text; CPH_OK otherwise (see out->outcome).
 */
cph_status_t cph_tts_speak(cph_tts_t *t, const char *text, size_t len, const cph_audio_sink_t *sink, cph_tts_result_t *out);
/* Absolute cap (clock value) for the following speak calls, including time spent waiting for the
 * sink; 0 = none. The dialogue sets the turn cap here. */
void cph_tts_set_deadline(cph_tts_t *t, uint32_t at);
/* Same as cph_tts_speak, with the text already spoken of the same reply (previous_text, may be NULL). */
cph_status_t cph_tts_speak_ctx(cph_tts_t *t, const char *text, size_t len, const char *previous_text,
                               const cph_audio_sink_t *sink, cph_tts_result_t *out);
cph_status_t cph_tts_build_request(cph_tts_t *t, size_t index, const char *text, size_t len, const cph_request_t **out);
void cph_tts_wipe_secrets(cph_tts_t *t);

#ifdef __cplusplus
}
#endif

#endif
