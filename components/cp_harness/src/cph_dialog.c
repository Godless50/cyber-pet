#include <string.h>

#include "cph_dialog.h"
#include "cph_internal.h"

const char *cph_stt_path_name(cph_stt_path_t p)
{
    switch (p) {
    case CPH_STT_PATH_REST: return "rest";
    case CPH_STT_PATH_LIVE: return "live";
    case CPH_STT_PATH_LIVE_RECONNECTED: return "live_reconnected";
    case CPH_STT_PATH_REST_FALLBACK: return "rest_fallback";
    }
    return "unknown";
}

static uint32_t dnow(const cph_dialog_t *d)
{
    return d->clock.now_ms(d->clock.ctx);
}

static void set_canned(cph_dialog_result_t *out, cph_canned_phrase_t p)
{
    out->canned = p;
    cph_canned_reply(p, &out->canned_reply);
    out->reply = &out->canned_reply;
}

/* LLM + TTS after a transcript is known. */
static void answer(const cph_dialog_t *d, const cph_context_t *ctx, const char *text, size_t len, uint32_t speech_end,
                   const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    uint32_t t0;
    cph_status_t st;
    if (len == 0) {
        set_canned(out, CPH_CANNED_NOT_HEARD);
        return;
    }
    t0 = dnow(d);
    out->llm_called = true;
    st = cph_harness_ask(d->llm, ctx, text, len, &out->llm);
    out->llm_ms = dnow(d) - t0;
    if (st != CPH_OK) {
        /* the transcript itself was unusable -> "not heard"; an internal error is not the user's fault */
        set_canned(out, st == CPH_ERR_INPUT ? CPH_CANNED_NOT_HEARD : CPH_CANNED_BROKEN);
        return;
    }
    out->reply = &out->llm.reply;
    if (out->llm.source == CPH_SRC_CANNED) {
        out->canned = out->llm.canned_phrase;
        return;
    }
    if (out->llm.reply.speech_len == 0) {
        return; /* sound / motion-only answer */
    }
    out->tts_called = true;
    if (cph_tts_speak(d->tts, out->llm.reply.speech, out->llm.reply.speech_len, sink, &out->tts) != CPH_OK ||
        (out->tts.outcome != CPH_OUT_OK && out->tts.audio_bytes == 0)) {
        out->canned = CPH_CANNED_NO_VOICE; /* reply mood / motions stay valid */
        return;
    }
    out->tts_ttfb_ms = out->tts.ttfb_ms;
    if (out->tts.first_audio_at != 0) {
        out->end_to_first_audio_ms = out->tts.first_audio_at - speech_end;
    }
}

/* Synthesises one segment into the sink (TTS on the dialogue's own transport). */
static void synth_segment(cph_dialog_result_t *out, const char *text, size_t len)
{
    const cph_dialog_t *d = out->dlg;
    cph_tts_result_t *r = &out->seg_tts;
    if (out->tts_dead) {
        return;
    }
    out->tts_called = true;
    if (cph_tts_speak_ctx(d->tts, text, len, out->spoken_len > 0 ? out->spoken : NULL, out->sink, r) != CPH_OK) {
        r->audio_bytes = 0;
        r->outcome = CPH_OUT_BUILD_ERROR;
    }
    if (out->tts_segments == 0) {
        out->tts = *r;
        out->tts_ttfb_ms = r->ttfb_ms;
        if (r->first_audio_at != 0) {
            out->end_to_first_audio_ms = r->first_audio_at - out->speech_end_ms;
        }
    } else {
        out->tts.audio_bytes += r->audio_bytes;
        out->tts.total_ms += r->total_ms;
        if (out->tts.first_audio_at == 0 && r->first_audio_at != 0) {
            out->tts.first_audio_at = r->first_audio_at;
            out->end_to_first_audio_ms = r->first_audio_at - out->speech_end_ms;
        }
    }
    out->tts_segments++;
    if (r->audio_bytes == 0 && r->outcome != CPH_OUT_OK) {
        out->tts_dead = true;
    }
    if (out->spoken_len + len + 1 < sizeof(out->spoken)) {
        memcpy(out->spoken + out->spoken_len, text, len);
        out->spoken_len += len;
        out->spoken[out->spoken_len] = '\0';
    }
}

/*
 * on_segment of the streaming turn (runs inside the LLM transport's on_chunk). Scheduling (review H1):
 *   - the FIRST segment is synthesised right here - it is what the user is waiting for (first sound =
 *     LLM time to first sentence + TTS first byte). The transport does not count this time against the
 *     LLM's deadline or stall clock; the LLM data meanwhile waits in the TCP buffers;
 *   - every later segment only goes into the bounded queue of this turn (out->seg_q) and the callback
 *     returns at once, so the LLM stream is read at network speed; the queue is spoken by the turn
 *     itself after the LLM stream ended (finish-reading-then-speak), bounded by the turn deadline.
 */
static bool speak_segment(void *user, const char *text, size_t len, uint32_t index)
{
    cph_dialog_result_t *out = (cph_dialog_result_t *)user;
    (void)index;
    if (out->tts_segments == 0 && out->seg_q_n == 0 && !out->tts_dead) {
        synth_segment(out, text, len);
        return true; /* keep receiving: later segments are queued even if this TTS failed */
    }
    if (out->seg_q_len + len > sizeof(out->seg_q) - 1u) {
        out->seg_q_dropped++; /* cannot happen with the speech caps; counted, never silently */
        return true;
    }
    memcpy(out->seg_q + out->seg_q_len, text, len);
    out->seg_q_len = (uint16_t)(out->seg_q_len + len);
    out->seg_q[out->seg_q_len] = '\0';
    if (out->seg_q_n < CPH_DIALOG_SEG_QUEUE) {
        out->seg_q_end[out->seg_q_n++] = (uint16_t)out->seg_q_len;
    } else {
        out->seg_q_end[CPH_DIALOG_SEG_QUEUE - 1u] = (uint16_t)out->seg_q_len; /* merge into the last entry */
    }
    return true;
}

/* Speaks the queued segments after the LLM stream ended, within the turn deadline. */
static void drain_queue(const cph_dialog_t *d, cph_dialog_result_t *out)
{
    uint32_t limit = d->turn_deadline_ms != 0 ? d->turn_deadline_ms : 30000u;
    size_t i, start = 0;
    for (i = 0; i < out->seg_q_n; i++) {
        size_t end = out->seg_q_end[i];
        if (out->tts_dead) {
            break;
        }
        if (dnow(d) - out->speech_end_ms >= limit) {
            out->tts_skipped = (uint32_t)(out->seg_q_n - i); /* turn deadline: the rest is not voiced */
            break;
        }
        synth_segment(out, out->seg_q + start, end - start);
        start = end;
    }
}

/* ---- TTS over WebSocket (one session per reply) ---- */

static bool ws_mode(const cph_dialog_t *d)
{
    return d->tts_ws_cfg != NULL && d->tts_ws != NULL && d->tts_ws_stream.connect != NULL;
}

static void ws_open(const cph_dialog_t *d, cph_dialog_result_t *out)
{
    cph_ws_err_t e = cph_tts_ws_open(d->tts_ws, d->tts_ws_cfg, d->tts_ws_stream, d->rng, d->clock);
    out->tts_ws_open_ms = d->tts_ws->open_ms;
    if (e != CPH_WS_OK) {
        out->tts_ws_err = e;
        out->tts_ws_off = true; /* cannot open: HTTP TTS for this reply */
    }
}

/* metrics after every exchange with the socket */
static void ws_account(cph_dialog_result_t *out)
{
    const cph_tts_ws_t *w = out->dlg->tts_ws;
    if (w->first_audio_at != 0 && out->tts.first_audio_at == 0) {
        out->tts.first_audio_at = w->first_audio_at;
        out->end_to_first_audio_ms = w->first_audio_at - out->speech_end_ms;
        out->tts_ws_text_to_audio_ms = w->first_audio_at - w->first_text_at;
        out->tts_ttfb_ms = out->tts_ws_text_to_audio_ms;
    }
    if (w->sink_refused) {
        out->tts_dead = true;
    }
}

/* The socket failed. Before any audio: everything sent so far is voiced over HTTP and the rest of the
 * reply follows over HTTP. After audio started: the reply stays partial - a sentence is never restarted. */
static void ws_failed(cph_dialog_result_t *out, cph_ws_err_t e)
{
    cph_tts_ws_t *w = out->dlg->tts_ws;
    out->tts_ws_err = e;
    out->tts_ws_off = true;
    if (w->audio_bytes > 0) {
        cph_tts_ws_abort(w);
        out->tts_dead = true;
        return;
    }
    cph_tts_ws_abort(w);
    out->tts_ws_fallback = true;
    if (out->tts_ws_text_len > 0) {
        synth_segment(out, out->tts_ws_text, out->tts_ws_text_len);
    }
}

static void ws_pump(cph_dialog_result_t *out)
{
    cph_tts_ws_t *w = out->dlg->tts_ws;
    cph_ws_err_t e;
    if (out->tts_ws_off || !w->open) {
        return;
    }
    e = cph_tts_ws_poll(w, out->sink, 0);
    if (e != CPH_WS_OK && e != CPH_WS_TIMEOUT) {
        ws_failed(out, e);
    }
    ws_account(out);
}

/* on_segment with the TTS socket: push the sentence (flush = generate now) and drain what is ready */
static bool ws_segment(void *user, const char *text, size_t len, uint32_t index)
{
    cph_dialog_result_t *out = (cph_dialog_result_t *)user;
    const cph_dialog_t *d = out->dlg;
    cph_ws_err_t e;
    if (out->tts_dead) {
        return true;
    }
    if (!out->tts_ws_off && !d->tts_ws->open) {
        ws_open(d, out);
    }
    if (out->tts_ws_off) {
        return speak_segment(user, text, len, index); /* HTTP path (first now, rest queued) */
    }
    if (out->tts_ws_text_len + len < sizeof(out->tts_ws_text)) {
        memcpy(out->tts_ws_text + out->tts_ws_text_len, text, len);
        out->tts_ws_text_len += len;
        out->tts_ws_text[out->tts_ws_text_len] = '\0';
    }
    out->tts_ws_used = true;
    out->tts_called = true;
    out->tts_segments++;
    e = cph_tts_ws_send_text(d->tts_ws, text, len, true);
    if (e != CPH_WS_OK) {
        ws_failed(out, e);
        ws_account(out);
        return true;
    }
    ws_pump(out);
    return true;
}

static void ws_idle(void *user)
{
    ws_pump((cph_dialog_result_t *)user);
}

/* after the LLM stream: end of input, drain the rest of the audio within the turn deadline */
static void ws_complete(const cph_dialog_t *d, cph_dialog_result_t *out)
{
    uint32_t limit = d->turn_deadline_ms != 0 ? d->turn_deadline_ms : 30000u, el = dnow(d) - out->speech_end_ms;
    cph_ws_err_t e;
    if (out->tts_ws_off || !d->tts_ws->open) {
        return;
    }
    if (out->tts_ws_text_len == 0) {
        cph_tts_ws_close_unused(d->tts_ws); /* silent / empty answer: nothing generated */
        return;
    }
    e = cph_tts_ws_finish(d->tts_ws, out->sink, el < limit ? limit - el : 1u);
    if (e != CPH_WS_OK) {
        ws_failed(out, e);
    }
    ws_account(out);
}

static void answer_stream(const cph_dialog_t *d, const cph_context_t *ctx, const char *text, size_t len,
                          uint32_t speech_end, const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    cph_stream_callbacks_t cb;
    uint32_t t0;
    cph_status_t st;
    size_t i;
    if (len == 0) {
        set_canned(out, CPH_CANNED_NOT_HEARD);
        return;
    }
    out->dlg = d;
    out->sink = sink;
    out->speech_end_ms = speech_end;
    out->llm_streamed = true;
    memset(&cb, 0, sizeof(cb));
    cb.on_segment = ws_mode(d) ? ws_segment : speak_segment;
    cb.on_idle = ws_mode(d) ? ws_idle : NULL;
    cb.user = out;
    cb.segmenter = d->segmenter;
    if (cb.segmenter.min_chars == 0 && cb.segmenter.max_chars == 0) {
        cb.segmenter = cph_segmenter_defaults();
    }
    t0 = dnow(d);
    out->llm_called = true;
    st = cph_harness_ask_stream(d->llm, d->stream_state, ctx, text, len, &cb, &out->llm);
    out->llm_ms = dnow(d) - t0;
    if (st == CPH_OK && out->llm.source == CPH_SRC_LLM) {
        if (ws_mode(d)) {
            ws_complete(d, out);
        }
        drain_queue(d, out); /* every delivered segment (also of a partial answer) is the robot's answer */
    } else if (ws_mode(d) && d->tts_ws->open) {
        cph_tts_ws_close_unused(d->tts_ws); /* pre-opened, answer canned: closed without any text */
    }
    if (st != CPH_OK) {
        set_canned(out, st == CPH_ERR_INPUT ? CPH_CANNED_NOT_HEARD : CPH_CANNED_BROKEN);
        return;
    }
    out->llm_first_segment_ms = out->llm.first_segment_ms;
    for (i = 0; i < out->llm.attempt_count; i++) {
        if ((int)out->llm.attempts[i].provider_index == out->llm.provider_index && out->llm.attempts[i].ttft_ms != 0) {
            out->llm_ttft_ms = out->llm.attempts[i].ttft_ms;
        }
    }
    out->reply = &out->llm.reply;
    if (out->tts_ws_used) {
        out->tts.audio_bytes += d->tts_ws->audio_bytes; /* socket audio + HTTP fallback audio */
    }
    if (out->llm.source == CPH_SRC_CANNED) {
        out->canned = out->llm.canned_phrase;
        return;
    }
    if (out->tts_called && out->tts.audio_bytes == 0 && out->tts_dead) {
        out->canned = CPH_CANNED_NO_VOICE; /* nothing was heard; mood / motions of a full reply stay */
    }
}

static void init_out(cph_dialog_result_t *out)
{
    memset(out, 0, sizeof(*out));
    out->canned = CPH_CANNED_NONE;
    out->stt.model_index = -1;
    out->stt.model = "";
    cph_reply_reset(&out->canned_reply);
    out->reply = &out->canned_reply;
}

static bool rest_stt(const cph_dialog_t *d, const cph_audio_source_t *audio, cph_dialog_result_t *out)
{
    return cph_stt_transcribe(d->stt, audio, &out->stt) == CPH_OK && out->stt.outcome == CPH_OUT_OK;
}

static void answer_any(const cph_dialog_t *d, const cph_context_t *ctx, const char *text, size_t len,
                       uint32_t speech_end, const cph_audio_sink_t *sink, cph_dialog_result_t *out, bool stream)
{
    if (stream) {
        answer_stream(d, ctx, text, len, speech_end, sink, out);
    } else {
        answer(d, ctx, text, len, speech_end, sink, out);
    }
}

static cph_status_t turn_rest(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                              const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out,
                              bool stream)
{
    if (d == NULL || d->stt == NULL || d->llm == NULL || d->tts == NULL || d->clock.now_ms == NULL || audio == NULL ||
        sink == NULL || out == NULL || (stream && d->stream_state == NULL)) {
        return CPH_ERR_ARG;
    }
    init_out(out);
    if (speech_end_ms == 0) {
        speech_end_ms = dnow(d);
    }
    out->stt_path = CPH_STT_PATH_REST;
    if (!rest_stt(d, audio, out)) {
        out->stt_ms = dnow(d) - speech_end_ms;
        set_canned(out, CPH_CANNED_NOT_HEARD);
    } else {
        out->stt_ms = dnow(d) - speech_end_ms;
        answer_any(d, ctx, out->stt.text, out->stt.text_len, speech_end_ms, sink, out, stream);
    }
    out->total_ms = dnow(d) - speech_end_ms;
    return CPH_OK;
}

cph_status_t cph_dialog_turn(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                             const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    return turn_rest(d, audio, speech_end_ms, ctx, sink, out, false);
}

cph_status_t cph_dialog_turn_stream(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                                    const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    return turn_rest(d, audio, speech_end_ms, ctx, sink, out, true);
}

/* ---- live ---- */

typedef struct {
    const cph_dialog_t *d;
    const cph_live_audio_t *a;
    cph_dialog_result_t *out;
    size_t kept;
    bool overflow;
    bool live;
} live_ctx_t;

static void forward_event(void *user, const cph_stt_event_t *ev)
{
    live_ctx_t *c = (live_ctx_t *)user;
    if (ev->type == CPH_SE_INTERIM) {
        c->out->live_interims++;
    } else if (ev->type == CPH_SE_FINAL) {
        c->out->live_finals++;
    }
    if (c->a->on_event != NULL) {
        c->a->on_event(c->a->event_user, ev);
    }
}

static bool open_session(live_ctx_t *c)
{
    const cph_dialog_t *d = c->d;
    cph_ws_err_t e = cph_stt_stream_open(d->live, d->live_cfg, d->live_stream, d->rng, d->clock);
    if (e == CPH_WS_OK) {
        c->out->live_open_ms = d->live->open_ms;
    }
    return e == CPH_WS_OK;
}

/* One reconnect: reopen and re-send everything kept so far. */
static bool reconnect(live_ctx_t *c)
{
    size_t off = 0;
    cph_stt_stream_abort(c->d->live);
    if (c->out->live_reconnects > 0 || c->overflow) {
        return false;
    }
    c->out->live_reconnects++;
    if (!open_session(c)) {
        return false;
    }
    while (off < c->kept) {
        size_t n = c->kept - off < 8192u ? c->kept - off : 8192u;
        if (cph_stt_stream_feed(c->d->live, c->a->keep + off, n) != CPH_WS_OK) {
            return false;
        }
        off += n;
    }
    return true;
}

static void drain_events(live_ctx_t *c)
{
    cph_stt_event_t *ev = &c->out->live_ev;
    while (c->live) {
        cph_ws_err_t e = cph_stt_stream_poll(c->d->live, 0, ev);
        if (e == CPH_WS_TIMEOUT) {
            return;
        }
        if (e != CPH_WS_OK) {
            c->live = reconnect(c);
            return;
        }
        forward_event(c, ev);
        if (ev->type == CPH_SE_ERROR) {
            /* server error / unreadable result: the live transcript cannot be trusted -> REST at the end,
             * no reconnect (the same message would come again) */
            cph_stt_stream_abort(c->d->live);
            c->live = false;
            return;
        }
    }
}

static cph_status_t turn_live(const cph_dialog_t *d, const cph_live_audio_t *a, const cph_context_t *ctx,
                              const cph_audio_sink_t *sink, cph_dialog_result_t *out, bool stream)
{
    live_ctx_t c;
    uint8_t *buf = out != NULL ? out->live_buf : NULL; /* 100 ms at 16 kHz mono PCM16, off the stack */
    uint32_t t_start, speech_end, max_ms;
    bool eos = false, have_text = false;
    if (d == NULL || d->stt == NULL || d->llm == NULL || d->tts == NULL || d->clock.now_ms == NULL ||
        d->live_cfg == NULL || d->live == NULL || a == NULL || a->read == NULL || a->keep == NULL || sink == NULL ||
        out == NULL || (stream && d->stream_state == NULL)) {
        return CPH_ERR_ARG;
    }
    init_out(out);
    memset(&c, 0, sizeof(c));
    c.d = d;
    c.a = a;
    c.out = out;
    max_ms = a->max_utterance_ms != 0 ? a->max_utterance_ms : 30000u;
    t_start = dnow(d);
    c.live = open_session(&c) || open_session(&c); /* one retry */
    out->stt_path = c.live ? CPH_STT_PATH_LIVE : CPH_STT_PATH_REST_FALLBACK;
    out->dlg = d;
    if (stream && ws_mode(d) && d->tts_ws_preopen) {
        /* the TTS handshake happens while the user is still speaking (the microphone queue holds the
         * audio meanwhile), i.e. off the critical path of the reply */
        ws_open(d, out);
        out->tts_ws_preopened = !out->tts_ws_off;
    }
    while (!eos && dnow(d) - t_start < max_ms) {
        size_t n = a->read(a->user, buf, sizeof(out->live_buf), 20, &eos);
        if (n > sizeof(out->live_buf)) {
            n = 0;
        }
        n -= n % cph_pcm_frame_bytes(d->live_cfg->format);
        if (n > 0) {
            if (c.kept + n <= a->keep_cap) {
                memcpy(a->keep + c.kept, buf, n);
                c.kept += n;
            } else {
                c.overflow = true;
            }
            if (c.live && cph_stt_stream_feed(d->live, buf, n) != CPH_WS_OK) {
                c.live = reconnect(&c);
            }
        }
        drain_events(&c);
        if (out->tts_ws_preopened && d->tts_ws->open) {
            (void)cph_tts_ws_poll(d->tts_ws, NULL, 0); /* pings / keepalive while the user speaks */
        }
    }
    speech_end = dnow(d);
    if (c.live) {
        cph_ws_err_t e = cph_stt_stream_finish(d->live, forward_event, &c);
        if (e == CPH_WS_OK) {
            have_text = true;
            memcpy(out->stt.text, d->live->final_text, d->live->final_len + 1);
            out->stt.text_len = d->live->final_len;
            out->stt.clipped = d->live->final_clipped;
            out->stt.outcome = CPH_OUT_OK;
            out->stt_path = out->live_reconnects > 0 ? CPH_STT_PATH_LIVE_RECONNECTED : CPH_STT_PATH_LIVE;
        } else {
            cph_stt_stream_abort(d->live);
        }
    }
    if (!have_text) {
        out->stt_path = CPH_STT_PATH_REST_FALLBACK;
        if (!c.overflow && c.kept > 0) {
            cph_mem_audio_t mem;
            cph_audio_source_t src = cph_mem_audio_source(&mem, a->keep, c.kept);
            have_text = rest_stt(d, &src, out);
        }
    }
    out->stt_ms = dnow(d) - speech_end;
    if (!have_text) {
        set_canned(out, CPH_CANNED_NOT_HEARD);
        if (out->tts_ws_preopened && d->tts_ws->open) {
            cph_tts_ws_close_unused(d->tts_ws); /* nothing to say: closed without any text */
        }
    } else {
        answer_any(d, ctx, out->stt.text, out->stt.text_len, speech_end, sink, out, stream);
    }
    out->total_ms = dnow(d) - speech_end;
    return CPH_OK;
}

cph_status_t cph_dialog_turn_live(const cph_dialog_t *d, const cph_live_audio_t *a, const cph_context_t *ctx,
                                  const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    return turn_live(d, a, ctx, sink, out, false);
}

cph_status_t cph_dialog_turn_live_stream(const cph_dialog_t *d, const cph_live_audio_t *a, const cph_context_t *ctx,
                                         const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    return turn_live(d, a, ctx, sink, out, true);
}
