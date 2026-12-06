/*
 * ElevenLabs text-to-speech over WebSocket with streamed text input ("stream-input"), on the portable
 * RFC 6455 client (cph_ws) over any cph_stream_t. One session per reply: the sentences of the streamed
 * LLM answer are pushed into the open socket as they come, so prosody is continuous across sentences
 * (replaces one HTTP request per sentence with previous_text).
 *
 * Protocol (sources: ElevenLabs AsyncAPI 2.6.0 "V 1 Text To Speech Voice Id Stream Input", published at
 * elevenlabs.io/docs/api-reference/text-to-speech/v-1-text-to-speech-voice-id-stream-input; Python SDK
 * elevenlabs 2.79.0 realtime_tts.py, url_utils.py, core/client_wrapper.py, types/initialize_connection.py,
 * send_text.py, close_connection.py, audio_output.py, final_output.py):
 *   GET wss://api.elevenlabs.io/v1/text-to-speech/{voice_id}/stream-input?model_id=..&output_format=..
 *       [&language_code=..][&inactivity_timeout=..][&auto_mode=..][&sync_alignment=..]
 *   header xi-api-key: <key>                       (AsyncAPI bindings.ws.headers; SDK client_wrapper)
 *   -> {"text":" ","voice_settings":{..},"generation_config":{"chunk_length_schedule":[..]}}   first message
 *   -> {"text":"Предложение. ","flush":true}      text chunks; text "should always end with a single space"
 *   -> {"text":""}                                 end of input (CloseConnection)
 *   <- {"audio":"<base64>","alignment":{..},"normalizedAlignment":{..}}  (AudioOutput)
 *   <- {"isFinal":true}                            (FinalOutput: "audio will be null")
 *   <- error: the SDK treats a message with "message" as an error body [НЕ ПРОВЕРЕНО: exact shape]
 *   close codes other than 1000 are errors (SDK).
 * [НЕ ПРОВЕРЕНО] (config with defaults): whether a {"text":" "} message resets the inactivity timer
 * (keepalive_ms, default 15000 < inactivity_timeout 20 s), billing of a session that received no text, the
 * size of one audio message (server chunking), language_code support per model.
 *
 * Audio messages can be large (base64 PCM in JSON): the socket uses cph_ws's streaming receive and a
 * small incremental scanner (no cJSON DOM): only the top-level "audio" string (decoded from base64 on
 * the fly, no second copy), "isFinal" and error fields are kept; alignment objects are skipped. Audio
 * reaches the sink in whole sample frames (frame <= 8 bytes, carry across messages).
 *
 * Threading: one network task, no locks, no hidden threads. Blocking: open <= connect_timeout_ms (plus
 * the stream's slice); send_text <= write_timeout_ms + one slice; poll(timeout) <= timeout + one slice
 * (0 = only what is already buffered / readable); finish <= its timeout + one slice.
 */
#ifndef CPH_TTS_WS_H
#define CPH_TTS_WS_H

#include "cph_audio.h"
#include "cph_ws.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_TTS_WS_MAX_MESSAGE (2u * 1024u * 1024u)

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const char *host;           /* default "api.elevenlabs.io" */
    uint16_t port;              /* default 443 */
    bool tls;                   /* default true */
    bool allow_insecure;        /* tls = false with a key only if set (local tests) */
    const char *api_key;        /* sent as xi-api-key in the upgrade request */
    const char *voice_id;
    const char *model_id;       /* default "eleven_flash_v2_5" */
    const char *language_code;  /* default "ru"; "" = omit */
    const char *output_format;  /* default "pcm_16000" */
    cph_pcm_format_t format;    /* what output_format means for the sink (frame <= 8 bytes) */
    uint16_t inactivity_timeout_s; /* default 20 (AsyncAPI default 20, max 180); 0 = omit */
    bool auto_mode;             /* default false (omitted when false) */
    uint16_t chunk_schedule[4]; /* generation_config.chunk_length_schedule; all 0 = omit (server default
                                   120,160,250,290); each 50..500 */
    float stability, similarity_boost, style, speed; /* voice_settings; negative = omit */
    const char *extra_query;    /* appended raw (validated), default "" */
    uint32_t connect_timeout_ms;   /* default 3000 */
    uint32_t write_timeout_ms;     /* default 300 */
    uint32_t keepalive_ms;         /* {"text":" "} after this much silence on our side, default 15000 */
    uint32_t first_audio_timeout_ms; /* no audio this long after the first text -> the session fails (HTTP
                                        fallback), default 2500; 0 = off */
    uint32_t max_message;          /* default CPH_TTS_WS_MAX_MESSAGE: one generation chunk of at most 500
                                      characters (the schedule maximum) ~ 30 s of PCM16 at 16 kHz = 0.96 MB,
                                      x 4/3 base64 + alignment arrays < 2 MB; streamed, costs no memory */
} cph_tts_ws_cfg_t;

void cph_tts_ws_cfg_defaults(cph_tts_ws_cfg_t *c);
cph_status_t cph_tts_ws_cfg_validate(const cph_tts_ws_cfg_t *c);
/* "/v1/text-to-speech/{voice_id}/stream-input?model_id=...", CPH_ERR_NO_SPACE / CPH_ERR_CONFIG. */
cph_status_t cph_tts_ws_build_path(const cph_tts_ws_cfg_t *c, char *out, size_t cap);
/* The first (InitializeConnection) message. */
size_t cph_tts_ws_build_init(const cph_tts_ws_cfg_t *c, char *out, size_t cap);

typedef enum {
    CPH_TWS_SC_BEFORE = 0,
    CPH_TWS_SC_KEY_OR_END,
    CPH_TWS_SC_KEY,
    CPH_TWS_SC_COLON,
    CPH_TWS_SC_VALUE,
    CPH_TWS_SC_STR,
    CPH_TWS_SC_SCALAR,
    CPH_TWS_SC_NESTED,
    CPH_TWS_SC_AFTER,
    CPH_TWS_SC_DONE,
    CPH_TWS_SC_ERROR
} cph_tws_scan_state_t;

/* Incremental scanner of one server message (exposed for tests / fuzzing). */
typedef struct {
    cph_tws_scan_state_t state;
    char key[16];
    size_t key_len;
    bool key_overflow;
    uint8_t target;       /* 0 none, 1 audio, 2 message / error text, 3 isFinal scalar */
    bool esc;
    unsigned depth;
    bool in_str;
    char scalar[8];
    size_t scalar_len;
    /* base64 */
    uint8_t quad[4];
    size_t quad_len;
    bool b64_pad;         /* a padded quad ended the base64 text */
    uint8_t pads;         /* '=' in the current quad */
    bool b64_bad;
    /* results */
    bool is_final;
    bool has_error;
    char error[128];
    size_t error_len;
    size_t audio_bytes;   /* decoded bytes of this message */
    void (*on_audio)(void *user, const uint8_t *pcm, size_t len);
    void *user;
    uint8_t out[384];     /* decoded bytes not yet handed on */
    size_t out_len;
} cph_tws_scan_t;

void cph_tws_scan_init(cph_tws_scan_t *s, void (*on_audio)(void *user, const uint8_t *pcm, size_t len), void *user);
void cph_tws_scan_feed(cph_tws_scan_t *s, const uint8_t *d, size_t len);
/* End of the message: flushes decoded bytes; false if the message was not a complete JSON object or the
 * audio was not valid base64. */
bool cph_tws_scan_finish(cph_tws_scan_t *s);

typedef struct {
    cph_ws_t ws;
    cph_tts_ws_cfg_t cfg;
    cph_clock_t clock;
    char path[640];
    char tx[1400];            /* outgoing JSON */
    cph_tws_scan_t scan;
    const cph_audio_sink_t *sink;
    uint8_t pend[2048];       /* decoded PCM not yet taken by the sink (back-pressure buffer) */
    size_t pend_len;
    size_t overflow_dropped;  /* bytes lost because pend was full (0 by construction) */
    bool no_audio_in_time;    /* first_audio_timeout_ms expired */
    size_t frame;
    bool open;
    bool final_seen;
    bool server_error;
    bool sink_refused;
    bool end_sent;
    char error[128];
    uint32_t last_send_ms;
    /* metrics */
    uint32_t open_ms;          /* connect + TLS + upgrade + init message */
    uint32_t first_text_at;    /* clock value of the first text chunk (0 = none) */
    uint32_t first_audio_at;   /* clock value of the first audio byte to the sink (0 = none) */
    size_t audio_bytes;        /* delivered to the sink */
    uint32_t messages, keepalives, texts;
    uint32_t binary_ignored;   /* binary frames received and ignored */
    uint32_t audio_messages;   /* messages that carried audio */
    size_t text_bytes;
    bool dropped_tail;         /* the audio ended with half a frame */
    cph_ws_err_t last_err;
} cph_tts_ws_t;

/* Connect + upgrade + first message. The session keeps no pointer to cfg strings beyond what cfg holds. */
cph_ws_err_t cph_tts_ws_open(cph_tts_ws_t *s, const cph_tts_ws_cfg_t *cfg, cph_stream_t stream, cph_rng_t rng,
                             cph_clock_t clock);
/* Sends one text chunk (valid UTF-8, <= 1000 bytes; a trailing space is added when missing). flush asks
 * the server to generate the buffered text now (used per sentence). */
cph_ws_err_t cph_tts_ws_send_text(cph_tts_ws_t *s, const char *text, size_t len, bool flush);
/* Receives for up to timeout_ms, audio into sink. OK = at least one message processed, TIMEOUT = none
 * (session fine; sends a keepalive when due), CLOSED / IO / PROTOCOL = session over. */
cph_ws_err_t cph_tts_ws_poll(cph_tts_ws_t *s, const cph_audio_sink_t *sink, uint32_t timeout_ms);
/* End of input ({"text":""}) and drain until isFinal / close / timeout. OK when isFinal arrived. */
cph_ws_err_t cph_tts_ws_finish(cph_tts_ws_t *s, const cph_audio_sink_t *sink, uint32_t timeout_ms);
/* Clean close without generating anything (pre-opened socket that was not used): end of input, close 1000. */
void cph_tts_ws_close_unused(cph_tts_ws_t *s);
void cph_tts_ws_abort(cph_tts_ws_t *s);

#ifdef __cplusplus
}
#endif

#endif
