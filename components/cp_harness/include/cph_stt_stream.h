/*
 * Live (streaming) speech recognition over WebSocket - Deepgram live API (wss://api.deepgram.com/v1/listen).
 *
 * Facts (source: official Python SDK deepgram-sdk 7.19.0 from PyPI, listen/v1/raw_client.py `connect`,
 * listen/v1/socket_client.py, listen/v1/types/listen_v1_*.py, environment.py):
 *   URL wss://api.deepgram.com/v1/listen?<query>; auth header on the upgrade request
 *   "Authorization: Token <key>"; query params model, language, encoding (linear16, ...), sample_rate,
 *   channels, interim_results ("true"/"false"), endpointing (ms or false), utterance_end_ms,
 *   vad_events, smart_format, punctuate; audio = binary frames; control = JSON text frames
 *   {"type":"KeepAlive"}, {"type":"Finalize"}, {"type":"CloseStream"}; server messages
 *   {"type":"Results", is_final, speech_final, from_finalize, start, duration,
 *    channel:{alternatives:[{transcript, confidence, ...}]}}, {"type":"UtteranceEnd", last_word_end},
 *   {"type":"SpeechStarted", timestamp}, {"type":"Metadata", request_id, duration, ...},
 *   {"type":"Error", variant, description, code?, message?}.
 * [НЕ ПРОВЕРЕНО]: idle timeout of the server / required KeepAlive period (default 4 s here), WebSocket
 *   close codes Deepgram uses, whether Finalize always yields a from_finalize result when no audio is
 *   pending (finish() also ends on timeout or Metadata), Russian support per model.
 *
 * Threading model: a session is single-threaded. open / feed / poll / finish / abort must all be called
 * from ONE task (the network task). The audio task must not call them; it hands PCM to the network task
 * through the caller's own bounded queue (or the read callback of cph_dialog_turn_live). feed() blocks
 * at most cfg.write_timeout_ms; poll(0) never blocks. No locks inside.
 */
#ifndef CPH_STT_STREAM_H
#define CPH_STT_STREAM_H

#include "cph_audio.h"
#include "cph_stt.h"
#include "cph_ws.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t magic; /* CPH_CFG_MAGIC, set by the *_defaults() function (mandatory) */
    const char *host;        /* default "api.deepgram.com" */
    uint16_t port;           /* default 443 */
    bool tls;                /* default true (wss) */
    const char *path;        /* default "/v1/listen" */
    const char *api_key;
    const char *auth_scheme; /* default "Token" */
    const char *model;       /* default "nova-3" */
    const char *language;    /* default "ru" */
    cph_pcm_format_t format; /* -> encoding=linear16&sample_rate&channels */
    bool interim_results;    /* default true */
    int32_t endpointing_ms;  /* default 300; -1 = "false"; 0 = not sent */
    uint32_t utterance_end_ms; /* default 1000; 0 = not sent */
    bool vad_events;         /* default true */
    bool smart_format;       /* default true */
    bool punctuate;          /* default true */
    const char *extra_query; /* appended after '&', "" = none */
    uint32_t connect_timeout_ms;  /* TCP + TLS + upgrade, default 3000 */
    uint32_t write_timeout_ms;    /* per feed(), default 200 */
    uint32_t keepalive_ms;        /* KeepAlive after this much send-idle time, default 4000 [НЕ ПРОВЕРЕНО] */
    uint32_t finalize_timeout_ms; /* end of speech -> final transcript, default 2500 */
    size_t max_message;           /* default 32768 (= CPH_WS_MAX_MESSAGE_BYTES): a long final Results
                                     message with word timings (~80 bytes per word) must fit */
    bool allow_insecure;          /* permit tls=false while an API key is set (local tests only), default false */
} cph_stt_stream_cfg_t;

void cph_stt_stream_cfg_defaults(cph_stt_stream_cfg_t *cfg);
cph_status_t cph_stt_stream_cfg_validate(const cph_stt_stream_cfg_t *cfg);

typedef enum {
    CPH_SE_NONE = 0,
    CPH_SE_INTERIM,        /* Results with is_final = false */
    CPH_SE_FINAL,          /* Results with is_final = true (segment appended to the transcript) */
    CPH_SE_UTTERANCE_END,
    CPH_SE_SPEECH_STARTED,
    CPH_SE_METADATA,
    CPH_SE_ERROR,          /* server Error message (description in text) */
    CPH_SE_OTHER,          /* unknown message type (ignored) */
    CPH_SE_CLOSED          /* connection ended */
} cph_stt_event_type_t;

typedef struct {
    cph_stt_event_type_t type;
    char text[CPH_TRANSCRIPT_MAX_BYTES + 1]; /* transcript of the segment / error description */
    size_t text_len;
    bool speech_final;
    bool from_finalize;
    uint32_t start_ms, duration_ms; /* audio timeline of the segment */
    uint32_t at_ms;                 /* clock value when the event was received */
} cph_stt_event_t;

#define CPH_LIVE_JSON_MAX_VALUES 8192u

/* Parses one Deepgram live server message (exposed for fuzzing). false = not a valid message.
 * A Results message that cannot be parsed (too complex / malformed) yields CPH_SE_ERROR, so the turn
 * falls back to REST instead of silently dropping words. json must be NUL-terminated at json[len]. */
bool cph_deepgram_live_parse(const char *json, size_t len, cph_stt_event_t *ev);

typedef struct {
    cph_ws_t ws;
    cph_stt_stream_cfg_t cfg;
    cph_clock_t clock;
    char path[768];
    char auth[512];
    char final_text[CPH_TRANSCRIPT_MAX_BYTES + 1];
    size_t final_len;
    bool final_clipped;
    bool open;
    bool finalize_sent;
    bool finalize_confirmed;
    uint32_t last_send_ms;
    uint32_t open_ms;            /* connect + handshake time */
    size_t audio_bytes_sent;
    uint32_t finals, interims, keepalives;
    cph_ws_err_t last_err;
    uint16_t close_code;
    cph_stt_event_t finish_ev;   /* internal: event buffer of cph_stt_stream_finish (kept off the stack) */
} cph_stt_stream_t;

/* Builds the path + query of the upgrade request into s->path (also used by cph_cli to print it). */
cph_status_t cph_stt_stream_build_path(const cph_stt_stream_cfg_t *cfg, char *path, size_t cap);
/* Connects and upgrades. On failure the session is closed and s->last_err / s->ws.http_status say why. */
cph_ws_err_t cph_stt_stream_open(cph_stt_stream_t *s, const cph_stt_stream_cfg_t *cfg, cph_stream_t stream,
                                 cph_rng_t rng, cph_clock_t clock);
/* Sends PCM (whole sample frames) as binary frames of at most 8 KB. */
cph_ws_err_t cph_stt_stream_feed(cph_stt_stream_t *s, const uint8_t *pcm, size_t len);
/* Waits up to timeout_ms for one event; sends KeepAlive when send-idle. CPH_WS_TIMEOUT = no event. */
cph_ws_err_t cph_stt_stream_poll(cph_stt_stream_t *s, uint32_t timeout_ms, cph_stt_event_t *ev);
/*
 * End of speech: sends Finalize, collects results until a from_finalize final arrives (or the server
 * reports UtteranceEnd/Metadata, or finalize_timeout_ms passes), then CloseStream + close handshake.
 * on_event (optional) sees every event. CPH_WS_OK with s->final_text set (possibly empty) when the
 * session ended normally; s->finalize_confirmed says whether the server confirmed the finalisation.
 */
cph_ws_err_t cph_stt_stream_finish(cph_stt_stream_t *s, void (*on_event)(void *user, const cph_stt_event_t *ev),
                                   void *user);
void cph_stt_stream_abort(cph_stt_stream_t *s);

#ifdef __cplusplus
}
#endif

#endif
