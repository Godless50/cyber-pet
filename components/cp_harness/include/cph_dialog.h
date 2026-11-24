/*
 * One dialogue turn (spec 9.3 steps 4-8): audio -> STT -> LLM chain -> validated reply -> TTS of
 * speech_ru streamed to the speaker, with per-stage latency (spec stage 3: "end of user speech -> first
 * sound of the answer", target median <= 2.5 s).
 *
 * Fallbacks (spec 3.4 / 9.4):
 *   STT failed or empty transcript -> CPH_CANNED_NOT_HEARD, LLM not called;
 *   LLM chain exhausted             -> the canned phrase chosen by the harness, TTS not called;
 *   reply with empty speech         -> nothing to say (mood / motions still executed), no canned phrase;
 *   TTS failed before any audio     -> CPH_CANNED_NO_VOICE, the reply (mood, eyes, motions) is still returned;
 *   TTS failed after audio started  -> no canned phrase (the speaker already talks), tts.partial = true.
 * The caller plays `canned` (a recorded phrase) when it is not CPH_CANNED_NONE.
 *
 * Threading: cph_dialog_turn / cph_dialog_turn_live run entirely in the calling (network) task. The
 * sink callback runs in that task too and must not block for long (hand the PCM to the I2S task through
 * a queue); the live read callback is how the audio task hands recorded PCM to this task.
 */
#ifndef CPH_DIALOG_H
#define CPH_DIALOG_H

#include "cph_harness.h"
#include "cph_stt.h"
#include "cph_stt_stream.h"
#include "cph_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    cph_stt_t *stt;       /* REST STT chain (also the fallback of the live path) */
    cph_harness_t *llm;
    cph_tts_t *tts;
    cph_clock_t clock;
    /* live STT (cph_dialog_turn_live only) */
    const cph_stt_stream_cfg_t *live_cfg;
    cph_stream_t live_stream;
    cph_rng_t rng;
    cph_stt_stream_t *live; /* caller-allocated session (~40 KB) */
    /* streaming LLM (cph_dialog_turn_stream / _live_stream only) */
    cph_stream_state_t *stream_state; /* caller-allocated (~20 KB) */
    cph_segmenter_cfg_t segmenter;    /* zeroed = defaults */
} cph_dialog_t;

typedef enum {
    CPH_STT_PATH_REST = 0,
    CPH_STT_PATH_LIVE = 1,
    CPH_STT_PATH_LIVE_RECONNECTED = 2, /* live, after one reconnect */
    CPH_STT_PATH_REST_FALLBACK = 3     /* live failed, the kept audio went to REST */
} cph_stt_path_t;

typedef struct {
    cph_stt_path_t stt_path;
    cph_stt_result_t stt;   /* REST result (or a copy of the live transcript in text/text_len) */
    cph_result_t llm;
    cph_tts_result_t tts;
    bool llm_called;
    bool tts_called;
    cph_canned_phrase_t canned; /* CPH_CANNED_NONE when the answer is spoken by TTS (or silent) */
    const cph_reply_t *reply;   /* &llm.reply, or a canned reply */
    cph_reply_t canned_reply;
    /* latency (ms) */
    uint32_t live_open_ms;      /* connect + upgrade (live) */
    uint32_t stt_ms;            /* end of speech -> transcript */
    uint32_t llm_ms;
    uint32_t tts_ttfb_ms;       /* TTS request -> first audio byte */
    uint32_t end_to_first_audio_ms; /* end of speech -> first TTS audio byte (0 if none) */
    uint32_t total_ms;          /* end of speech -> turn finished */
    uint32_t live_reconnects;
    uint32_t live_interims, live_finals;
    /* streaming LLM */
    bool llm_streamed;
    uint32_t llm_ttft_ms;        /* LLM request -> first model token (answering attempt) */
    uint32_t llm_first_segment_ms; /* LLM ask start -> first speech segment */
    uint32_t tts_segments;       /* segments synthesised */
    bool tts_dead;               /* a segment failed before any audio: the rest was not voiced */
    char spoken[CPH_SPEECH_MAX_BYTES + 1]; /* previous_text for the next segment (internal) */
    size_t spoken_len;
    uint32_t speech_end_ms;      /* internal */
    cph_tts_result_t seg_tts;    /* internal: result of the segment being synthesised */
    uint8_t live_buf[3200];      /* internal: live capture buffer (kept off the task stack) */
    cph_stt_event_t live_ev;     /* internal: event being processed */
    const cph_dialog_t *dlg;     /* internal */
    const cph_audio_sink_t *sink;/* internal */
} cph_dialog_result_t;

/*
 * REST turn. speech_end_ms is the clock value at which the user stopped speaking (0 = now).
 * CPH_OK unless arguments are invalid.
 */
cph_status_t cph_dialog_turn(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                             const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out);

/*
 * Live capture for the streaming turn. read() returns up to cap bytes of PCM recorded so far (whole
 * frames), waiting at most timeout_ms; it sets *end_of_speech when the local VAD decided the user has
 * stopped (the remaining audio is still returned). `keep` must hold the whole utterance
 * (32 000 bytes per second at 16 kHz mono PCM16, e.g. 15 s = 480 KB in PSRAM): it is used to re-send
 * after a reconnect and for the REST fallback; if it overflows, the fallbacks are disabled.
 */
typedef struct {
    size_t (*read)(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *end_of_speech);
    void *user;
    uint8_t *keep;
    size_t keep_cap;
    uint32_t max_utterance_ms; /* safety stop, default 30000 when 0 */
    void (*on_event)(void *user, const cph_stt_event_t *ev); /* optional: interim / final events */
    void *event_user;
} cph_live_audio_t;

/*
 * Streaming turn: opens the Deepgram session (one retry), streams audio while it is recorded,
 * finalises at end of speech, then LLM + TTS as cph_dialog_turn. Reconnect policy: a dropped socket is
 * reopened once and the kept audio is re-sent; a second failure (or a failed finalisation) sends the
 * kept audio to the REST chain; if that fails too: CPH_CANNED_NOT_HEARD.
 */
cph_status_t cph_dialog_turn_live(const cph_dialog_t *d, const cph_live_audio_t *audio, const cph_context_t *ctx,
                                  const cph_audio_sink_t *sink, cph_dialog_result_t *out);

/*
 * Streaming variants: the LLM answer is streamed and every completed sentence is synthesised and played
 * WHILE the LLM stream is still open.
 *
 * Connection / threading design (one network task, no hidden threads): on_segment runs inside the LLM
 * transport's on_chunk callback; it performs the TTS request for that segment synchronously, nested, on
 * the TTS chain's OWN transport instance (a second HTTP connection, e.g. a second cph_esp_transport_t -
 * the LLM and TTS transports must be different instances), streaming the audio into the sink. While a
 * segment is synthesised the LLM socket is not read; its data waits in the TCP receive buffer (a reply is
 * 1-2 KB), so nothing is lost, and the LLM stall timeout must exceed one segment's synthesis time. The
 * sink must not block for the playback duration (hand the PCM to the I2S task through a queue big enough
 * for a sentence, e.g. 5 s = 160 KB in PSRAM). Latency: first audio = LLM time-to-first-segment + TTS
 * time-to-first-byte of that segment; later segments are synthesised back to back. The alternative
 * (a second task that drains a segment queue while the network task keeps reading the LLM) needs only a
 * different on_segment and no core change.
 * For ElevenLabs the text already spoken is sent as previous_text (cfg.send_previous_text).
 */
cph_status_t cph_dialog_turn_stream(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                                    const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out);
cph_status_t cph_dialog_turn_live_stream(const cph_dialog_t *d, const cph_live_audio_t *audio, const cph_context_t *ctx,
                                         const cph_audio_sink_t *sink, cph_dialog_result_t *out);

const char *cph_stt_path_name(cph_stt_path_t p);

#ifdef __cplusplus
}
#endif

#endif
