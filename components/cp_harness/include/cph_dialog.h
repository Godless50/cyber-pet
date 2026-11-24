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
#include "cph_tts_ws.h"
#include "cph_stt.h"
#include "cph_stt_stream.h"
#include "cph_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CPH_DIALOG_SEG_QUEUE 32u
#define CPH_DIALOG_MAGIC 0x444C4733u
#define CPH_LIVE_AUDIO_MAGIC 0x4C495633u

/* cph_dialog_init() is mandatory (review 3 #13): it zeroes the struct and sets the guard that every turn
 * entry point checks (a forgotten init is CPH_ERR_ARG, not a jump through a garbage pointer). */
typedef struct {
    uint32_t magic;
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
    uint32_t turn_deadline_ms;        /* THE turn cap (review 3 #2): absolute wall-clock bound from the end of
                                         speech for everything after it - STT, every LLM attempt (consumer
                                         time included), every TTS request, socket drains and fallbacks; when
                                         it is reached the turn stops cleanly (TOO_SLOW only if nothing was
                                         voiced). 0 = 30000 */
    /* optional: ElevenLabs TTS over WebSocket for the streaming turns (NULL = HTTP per sentence) */
    const cph_tts_ws_cfg_t *tts_ws_cfg;
    cph_stream_t tts_ws_stream;       /* its own byte stream (third connection) */
    cph_tts_ws_t *tts_ws;             /* caller-allocated session (~42 KB) */
    bool tts_ws_preopen;              /* live turns: open the TTS socket while the user is still speaking */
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
    char seg_q[CPH_SPEECH_MAX_BYTES + 1]; /* internal: queued segments (spoken after the LLM stream) */
    uint16_t seg_q_len;
    uint16_t seg_q_end[CPH_DIALOG_SEG_QUEUE];
    uint16_t seg_q_n;
    uint32_t seg_q_dropped;      /* segments that did not fit the queue (0 by construction) */
    uint32_t tts_skipped;        /* queued segments not voiced because the turn deadline passed */
    /* TTS over WebSocket */
    bool tts_ws_used;            /* the answer went (at least partly) through the TTS socket */
    bool tts_ws_preopened;
    bool tts_ws_fallback;        /* the socket failed before any audio: HTTP TTS voiced the text */
    uint32_t tts_ws_open_ms;     /* connect + TLS + upgrade + init message */
    uint32_t tts_ws_text_to_audio_ms; /* first text sent -> first audio byte */
    cph_ws_err_t tts_ws_err;
    bool tts_ws_off;             /* internal: HTTP TTS for the rest of this reply */
    uint32_t cap_at;             /* clock value of the turn cap */
    char voiced[CPH_SPEECH_MAX_BYTES + 1]; /* what was actually voiced (history) */
    size_t voiced_len;
    bool history_trimmed;        /* the history turn was replaced by the voiced text (+ "interrupted") */
    uint16_t ws_seg_end[CPH_DIALOG_SEG_QUEUE]; /* internal: segment ends in tts_ws_text */
    uint32_t ws_seg_mark[CPH_DIALOG_SEG_QUEUE]; /* internal: audio messages seen when the segment was sent */
    uint16_t ws_seg_n;
    char tts_ws_text[CPH_SPEECH_MAX_BYTES + 1]; /* internal: text sent over the socket */
    size_t tts_ws_text_len;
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
    uint32_t magic; /* cph_live_audio_init() is mandatory */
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
 * Streaming variants: the LLM answer is streamed; the first sentence is synthesised while the LLM stream
 * is still open, the rest right after it.
 *
 * Scheduling (one network task, no hidden threads; review H1): on_segment runs inside the LLM transport's
 * on_chunk callback.
 *   - Segment 1 is synthesised there, synchronously, on the TTS chain's OWN transport instance (a second
 *     HTTP connection - the LLM and TTS transports must be different instances), its audio streaming into
 *     the sink. Meanwhile the LLM socket is not read (its data waits in the TCP buffers). The LLM
 *     transport does NOT count this time: its timeout and stall clock measure only network waiting.
 *   - Segments 2..n go into a bounded queue owned by this turn (cph_dialog_result_t.seg_q); on_segment
 *     returns immediately, so the rest of the LLM stream is read at network speed. When the LLM stream has
 *     ended (and been validated, or became partial), the turn speaks the queue in order.
 *   Why not interleave "read an LLM slice / pump a TTS slice": both are blocking HTTP exchanges in this
 *   design; interleaving would need resumable state machines for both transports. Finish-reading-then-
 *   speak keeps one simple loop with these latencies: first sound = LLM time to first sentence + TTS time
 *   to first byte (unchanged); sentence k >= 2 starts at max(end of sentence k-1's synthesis, end of the
 *   LLM stream) + TTS first byte - the LLM usually finishes during sentence 1's synthesis, so in practice
 *   sentences follow back to back.
 * Bounds: the LLM response is bounded by the provider timeout / stall / total deadline counted on network
 * time only (a healthy provider never gets a timeout or a breaker failure because synthesis was slow);
 * each TTS request by the TTS chain's deadline; the whole turn by turn_deadline_ms (default 30 s after the
 * end of speech): queued sentences not started by then are skipped (tts_skipped). Every delivered segment
 * is spoken, also of a `partial` answer (it is what the harness stores in the history).
 * The sink must not block for the playback duration (hand the PCM to the I2S task through a queue big
 * enough for a sentence, e.g. 5 s = 160 KB in PSRAM). For ElevenLabs the text already spoken is sent as
 * previous_text (cfg.send_previous_text). ctx NULL: robot state unknown -> no motions (fail closed).
 */
cph_status_t cph_dialog_turn_stream(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                                    const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out);
cph_status_t cph_dialog_turn_live_stream(const cph_dialog_t *d, const cph_live_audio_t *audio, const cph_context_t *ctx,
                                         const cph_audio_sink_t *sink, cph_dialog_result_t *out);

const char *cph_stt_path_name(cph_stt_path_t p);
void cph_dialog_init(cph_dialog_t *d);
void cph_live_audio_init(cph_live_audio_t *a);

#ifdef __cplusplus
}
#endif

#endif
