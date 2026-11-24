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
        set_canned(out, CPH_CANNED_NOT_HEARD);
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

cph_status_t cph_dialog_turn(const cph_dialog_t *d, const cph_audio_source_t *audio, uint32_t speech_end_ms,
                             const cph_context_t *ctx, const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    if (d == NULL || d->stt == NULL || d->llm == NULL || d->tts == NULL || d->clock.now_ms == NULL || audio == NULL ||
        sink == NULL || out == NULL) {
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
        answer(d, ctx, out->stt.text, out->stt.text_len, speech_end_ms, sink, out);
    }
    out->total_ms = dnow(d) - speech_end_ms;
    return CPH_OK;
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
    cph_stt_event_t ev;
    while (c->live) {
        cph_ws_err_t e = cph_stt_stream_poll(c->d->live, 0, &ev);
        if (e == CPH_WS_TIMEOUT) {
            return;
        }
        if (e != CPH_WS_OK) {
            c->live = reconnect(c);
            return;
        }
        forward_event(c, &ev);
    }
}

cph_status_t cph_dialog_turn_live(const cph_dialog_t *d, const cph_live_audio_t *a, const cph_context_t *ctx,
                                  const cph_audio_sink_t *sink, cph_dialog_result_t *out)
{
    live_ctx_t c;
    uint8_t buf[3200]; /* 100 ms at 16 kHz mono PCM16 */
    uint32_t t_start, speech_end, max_ms;
    bool eos = false, have_text = false;
    if (d == NULL || d->stt == NULL || d->llm == NULL || d->tts == NULL || d->clock.now_ms == NULL ||
        d->live_cfg == NULL || d->live == NULL || a == NULL || a->read == NULL || a->keep == NULL || sink == NULL ||
        out == NULL) {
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
    while (!eos && dnow(d) - t_start < max_ms) {
        size_t n = a->read(a->user, buf, sizeof(buf), 20, &eos);
        if (n > sizeof(buf)) {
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
    } else {
        answer(d, ctx, out->stt.text, out->stt.text_len, speech_end, sink, out);
    }
    out->total_ms = dnow(d) - speech_end;
    return CPH_OK;
}
