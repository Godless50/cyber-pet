/*
 * Integration layer (second review): the REAL transport (cph_http1) under the harness and the streaming
 * dialogue, over scripted fake servers (fake_http for LLM / STT / TTS, fake_stream for the live
 * WebSocket), all on one fake clock. The unit tests use fake_transport, which bypasses cph_http1 and its
 * timing rules; these tests catch interactions such as "slow TTS inside the LLM callback".
 *
 * TTS synthesis time is modelled as server time on the TTS connection (fake_http.read_advance_ms per
 * read), i.e. NETWORK time of the TTS request and CONSUMER time of the LLM request.
 */
#include <stdlib.h>

#include "cJSON.h"
#include "cph_dialog.h"
#include "cph_http1.h"
#include "fake_http.h"
#include "fake_stream.h"
#include "heap_meter.h"
#include "test_util.h"

static uint32_t g_now;
static uint32_t clk(void *ctx)
{
    (void)ctx;
    return g_now;
}
static cph_clock_t clock_iface(void)
{
    cph_clock_t c;
    c.now_ms = clk;
    c.ctx = NULL;
    return c;
}

static fake_http_t g_llm_srv, g_tts_srv, g_stt_srv;
static cph_http1_t g_llm_c, g_tts_c, g_stt_c;
static cph_harness_t g_h;
static char *g_ws;
static cph_stream_state_t g_st;
static cph_stt_t g_stt;
static cph_tts_t g_tts;
static cph_dialog_result_t g_turn;
static cph_context_t g_ctx;
static uint8_t g_pcm[16000];
static uint8_t g_audio[3200];

/* ---- scripted responses ---- */

static size_t anth_sse(char *out, size_t cap, const char *doc, size_t piece, bool drop_after_half)
{
    size_t n = 0, pos = 0, len = strlen(doc);
    n += (size_t)snprintf(out + n, cap - n,
                          "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":9}}}\n\n"
                          "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":"
                          "{\"type\":\"text\",\"text\":\"\"}}\n\n");
    while (pos < len) {
        size_t k = len - pos < piece ? len - pos : piece;
        char frag[512];
        cJSON *s;
        char *esc;
        while (pos + k < len && ((unsigned char)doc[pos + k] & 0xC0u) == 0x80u) {
            k++;
        }
        memcpy(frag, doc + pos, k);
        frag[k] = '\0';
        s = cJSON_CreateString(frag);
        esc = cJSON_PrintUnformatted(s);
        n += (size_t)snprintf(out + n, cap - n,
                              "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
                              "{\"type\":\"text_delta\",\"text\":%s}}\n\n",
                              esc);
        cJSON_free(esc);
        cJSON_Delete(s);
        pos += k;
        if (drop_after_half && pos * 2 > len) {
            return n; /* the caller cuts the connection here */
        }
    }
    n += (size_t)snprintf(out + n, cap - n,
                          "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
                          "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
                          "\"usage\":{\"output_tokens\":120}}\n\n"
                          "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n");
    return n;
}

static char g_llm_resp[96000], g_sse[90000], g_tts_resp[4000];
static const char k_stt_body[] =
    "{\"metadata\":{\"duration\":0.5},\"results\":{\"channels\":[{\"alternatives\":[{\"transcript\":\"Привет!\"}]}]}}";
static char k_stt_resp[512];

static fh_resp_t g_llm_script[2], g_tts_script[16], g_stt_script[1];

/* the LLM answers `doc` as an SSE stream in 40-byte deltas, 300-byte reads, 40 ms per read */
static void script_llm(const char *doc, bool drop_mid)
{
    size_t bl = anth_sse(g_sse, sizeof(g_sse), doc, 40, drop_mid);
    size_t n;
    if (drop_mid) {
        n = (size_t)snprintf(g_llm_resp, sizeof(g_llm_resp),
                             "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: %zu\r\n\r\n%s",
                             bl + 5000, g_sse);
    } else {
        n = (size_t)snprintf(g_llm_resp, sizeof(g_llm_resp),
                             "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: %zu\r\n\r\n%s", bl, g_sse);
    }
    memset(g_llm_script, 0, sizeof(g_llm_script));
    g_llm_script[0].bytes = g_llm_resp;
    g_llm_script[0].len = n;
    if (drop_mid) {
        g_llm_script[0].close_after = true; /* EOF before Content-Length is reached */
    }
}

/* every TTS request returns 3200 bytes of audio; synthesis takes about tts_ms (server time) */
static void script_tts(uint32_t tts_ms)
{
    size_t i, hl;
    hl = (size_t)snprintf(g_tts_resp, sizeof(g_tts_resp), "HTTP/1.1 200 OK\r\nContent-Type: audio/pcm\r\nContent-Length: %u\r\n\r\n",
                          (unsigned)sizeof(g_audio));
    memcpy(g_tts_resp + hl, g_audio, sizeof(g_audio));
    memset(g_tts_script, 0, sizeof(g_tts_script));
    for (i = 0; i < 16; i++) {
        g_tts_script[i].bytes = g_tts_resp;
        g_tts_script[i].len = hl + sizeof(g_audio);
    }
    fh_init(&g_tts_srv, &g_now, g_tts_script, 16);
    g_tts_srv.read_chunk = 400; /* 9 reads per response */
    g_tts_srv.read_advance_ms = tts_ms / 9u;
}

static void setup(const char *doc, bool drop_mid, uint32_t tts_ms)
{
    static cph_provider_t ps[1];
    cph_harness_config_t c;
    cph_stt_cfg_t sc;
    cph_tts_cfg_t tc;
    size_t i;
    g_now = 1000;
    script_llm(doc, drop_mid);
    fh_init(&g_llm_srv, &g_now, g_llm_script, 1);
    g_llm_srv.read_chunk = 300;
    g_llm_srv.read_advance_ms = 40;
    script_tts(tts_ms);
    memset(g_stt_script, 0, sizeof(g_stt_script));
    snprintf(k_stt_resp, sizeof(k_stt_resp), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %u\r\n\r\n%s",
             (unsigned)strlen(k_stt_body), k_stt_body);
    g_stt_script[0].bytes = k_stt_resp;
    fh_init(&g_stt_srv, &g_now, g_stt_script, 1);
    g_stt_srv.read_chunk = 64;
    REQUIRE(cph_http1_init(&g_llm_c, NULL, fh_stream(&g_llm_srv), clock_iface()) == CPH_OK);
    REQUIRE(cph_http1_init(&g_tts_c, NULL, fh_stream(&g_tts_srv), clock_iface()) == CPH_OK);
    REQUIRE(cph_http1_init(&g_stt_c, NULL, fh_stream(&g_stt_srv), clock_iface()) == CPH_OK);
    cph_provider_cfg_defaults(&ps[0].cfg);
    ps[0].adapter = &cph_adapter_anthropic;
    ps[0].cfg.name = "claude";
    ps[0].cfg.base_url = "https://api.anthropic.com";
    ps[0].cfg.model = "claude-haiku-5-5";
    ps[0].cfg.api_key = "sk-ant-key0123456789";
    ps[0].cfg.stream = true;
    cph_harness_config_defaults(&c);
    c.providers = ps;
    c.provider_count = 1;
    c.transport = cph_http1_transport(&g_llm_c);
    c.clock = clock_iface();
    c.workspace_bytes = cph_harness_workspace_size(&c);
    if (g_ws == NULL) {
        g_ws = (char *)malloc(c.workspace_bytes);
    }
    c.workspace = g_ws;
    REQUIRE(cph_harness_init(&g_h, &c) == CPH_OK);
    cph_stt_cfg_defaults(&sc);
    sc.api_key = "dg-key-0123";
    REQUIRE(cph_stt_init(&g_stt, &cph_stt_deepgram, &sc, cph_http1_transport(&g_stt_c), clock_iface(), 7000) == CPH_OK);
    cph_tts_cfg_defaults(&tc);
    tc.api_key = "el-key-0123";
    tc.voice_id = "v1";
    REQUIRE(cph_tts_init(&g_tts, &cph_tts_elevenlabs, &tc, cph_http1_transport(&g_tts_c), clock_iface(), 20000) == CPH_OK);
    for (i = 0; i < sizeof(g_pcm); i++) {
        g_pcm[i] = (uint8_t)(i * 3u);
    }
    for (i = 0; i < sizeof(g_audio); i++) {
        g_audio[i] = (uint8_t)(i * 5u + 1u);
    }
    g_ctx = cph_context_default();
}

static size_t g_sink_bytes;
static bool sink_w(void *u, const uint8_t *p, size_t n)
{
    (void)u;
    (void)p;
    g_sink_bytes += n;
    return true;
}

static cph_dialog_t dialog(void)
{
    cph_dialog_t d;
    memset(&d, 0, sizeof(d));
    d.stt = &g_stt;
    d.llm = &g_h;
    d.tts = &g_tts;
    d.clock = clock_iface();
    d.stream_state = &g_st;
    return d;
}

static cph_status_t turn(const cph_context_t *ctx)
{
    cph_dialog_t d = dialog();
    cph_mem_audio_t mem;
    cph_audio_source_t src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    cph_audio_sink_t sk;
    sk.write = sink_w;
    sk.user = NULL;
    g_sink_bytes = 0;
    return cph_dialog_turn_stream(&d, &src, 0, ctx, &sk, &g_turn);
}

static const char k_doc3[] =
    "{\"speech_ru\":\"Привет, мой дорогой друг! Я сегодня очень рад тебя видеть. Давай поиграем в прятки во дворе, хорошо?\","
    "\"mood\":\"happy\",\"motion_plan\":[{\"action\":\"pet_wiggle\",\"param\":2,\"duration_ms\":600}]}";

/* H1: per-sentence synthesis 200 / 1800 / 3100 / 8000 ms. Before (synchronous TTS for every sentence, and
 * callback time counted by cph_http1): 3100 ms -> TIMEOUT (stall) after sentence 1; 1800 ms -> every
 * sentence spoken but outcome TIMEOUT (4500 ms provider timeout), plan dropped, breaker failure. */
static void test_slow_tts_does_not_fail_llm(void)
{
    static const uint32_t times[] = {200, 1800, 3100, 8000};
    size_t k;
    for (k = 0; k < sizeof(times) / sizeof(times[0]); k++) {
        setup(k_doc3, false, times[k]);
        REQUIRE(turn(&g_ctx) == CPH_OK);
        CHECK_EQ(g_turn.llm.source, CPH_SRC_LLM);
        CHECK(!g_turn.llm.partial);
        CHECK_EQ(g_turn.llm.attempts[0].outcome, CPH_OUT_OK);
        CHECK_EQ(g_turn.llm.attempt_count, 1);
        CHECK_EQ(g_turn.reply->plan_len, 1);              /* motions released */
        CHECK_EQ(g_turn.reply->mood, CPH_MOOD_HAPPY);
        CHECK_EQ(g_h.breakers[0].consecutive_failures, 0); /* healthy provider */
        CHECK_EQ(g_turn.tts_segments, 3);
        CHECK_STR(g_turn.spoken, g_turn.llm.reply.speech);
        CHECK_EQ(g_sink_bytes, 3u * sizeof(g_audio));
        CHECK_EQ(g_turn.tts_skipped, 0);
        /* the attempt's latency is provider time: the synthesis of sentence 1 is reported separately */
        CHECK(g_turn.llm.attempts[0].latency_ms < 4500u);
        CHECK(g_turn.llm.attempts[0].consumer_ms + 50u >= times[k]);
        /* first sound before the LLM stream ended; sentences 2..3 after it */
        CHECK(g_turn.end_to_first_audio_ms > 0 && g_turn.end_to_first_audio_ms < g_turn.stt_ms + g_turn.llm_ms);
        printf("    tts %4u ms/sentence: first sound %5u ms, LLM %5u ms (provider %4u ms), turn %6u ms\n",
               (unsigned)times[k], (unsigned)g_turn.end_to_first_audio_ms, (unsigned)g_turn.llm_ms,
               (unsigned)g_turn.llm.attempts[0].latency_ms, (unsigned)g_turn.total_ms);
    }
}

/* long multi-sentence answer (12 sentences): all queued sentences are spoken in order; with 8000 ms per
 * sentence the turn deadline (30 s) stops the queue and says how much was skipped */
static void test_long_answer_and_turn_deadline(void)
{
    static char doc[4000];
    snprintf(doc, sizeof(doc), "{\"speech_ru\":\"%s\",\"mood\":\"curious\",\"motion_plan\":[{\"action\":\"steer_look\","
                               "\"param\":10,\"duration_ms\":400}]}",
             "Раз два три четыре пять. Вышел зайчик погулять. Вдруг охотник выбегает. Прямо в зайчика стреляет. "
             "Пиф паф ой ой ой. Умирает зайчик мой. Принесли его домой. Оказался он живой. Это была считалка. "
             "Хочешь ещё одну такую. Я знаю их очень много. Скажи только слово.");
    setup(doc, false, 200);
    REQUIRE(turn(&g_ctx) == CPH_OK);
    CHECK(!g_turn.llm.partial);
    CHECK_EQ(g_turn.reply->plan_len, 1);
    CHECK_STR(g_turn.spoken, g_turn.llm.reply.speech);
    CHECK_EQ(g_turn.tts_segments, g_turn.llm.segments);
    CHECK(g_turn.tts_segments >= 5);
    CHECK_EQ(g_tts_srv.requests, g_turn.tts_segments);
    /* very slow synthesis: the LLM answer is still complete and valid, the queue stops at the deadline */
    setup(doc, false, 8000);
    REQUIRE(turn(&g_ctx) == CPH_OK);
    CHECK_EQ(g_turn.llm.attempts[0].outcome, CPH_OUT_OK);
    CHECK_EQ(g_turn.reply->plan_len, 1);
    CHECK(g_turn.tts_skipped > 0);
    CHECK(g_turn.tts_segments + g_turn.tts_skipped == g_turn.llm.segments);
    CHECK(g_turn.total_ms <= 30000u + 8000u + 1000u); /* deadline + the sentence in progress */
}

/* the stream dies after sentence 1 (real cph_http1: EOF before Content-Length): partial answer, the
 * delivered sentences are spoken, the history holds them as an interrupted assistant turn */
static void test_partial_over_real_transport(void)
{
    setup(k_doc3, true, 1800);
    REQUIRE(turn(&g_ctx) == CPH_OK);
    CHECK(g_turn.llm.partial);
    CHECK_EQ(g_turn.llm.attempts[0].outcome, CPH_OUT_NETWORK);
    CHECK_EQ(g_turn.reply->plan_len, 0);
    CHECK(g_turn.tts_segments >= 1);
    CHECK_STR(g_turn.spoken, g_turn.llm.reply.speech);
    REQUIRE(cph_history_count(cph_harness_history(&g_h)) == 1);
    {
        const char *u, *as;
        size_t ul, al;
        REQUIRE(cph_history_get(cph_harness_history(&g_h), 0, &u, &ul, &as, &al));
        CHECK(strstr(as, "\"interrupted\":true") != NULL);
    }
}

/* M3: NULL context = robot state unknown -> no motions, at every public entry point */
static fake_ws_server_t g_ws_srv;
static cph_stt_stream_t g_live;
static cph_stt_stream_cfg_t g_live_cfg;
static uint8_t g_keep[64000];
static uint32_t g_rng = 5;
static size_t g_mic_pos;

static size_t mic_read(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *eos)
{
    size_t n = sizeof(g_pcm) - g_mic_pos;
    (void)user;
    (void)timeout_ms;
    if (n > 3200) {
        n = 3200;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, g_pcm + g_mic_pos, n);
    g_mic_pos += n;
    g_now += 100;
    *eos = g_mic_pos >= sizeof(g_pcm);
    return n;
}

static cph_status_t live_turn(const cph_context_t *ctx, bool stream)
{
    static fs_event_t ev[1];
    static uint8_t fin[1024];
    static const char fin_json[] =
        "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":0.4,\"start\":0.0,\"is_final\":true,"
        "\"speech_final\":true,\"from_finalize\":true,\"channel\":{\"alternatives\":[{\"transcript\":\"Привет!\","
        "\"confidence\":0.95,\"words\":[]}]},\"metadata\":{\"request_id\":\"r\"}}";
    cph_dialog_t d = dialog();
    cph_live_audio_t a;
    cph_audio_sink_t sk;
    fs_init(&g_ws_srv, &g_now);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "Finalize";
    ev[0].bytes = fin;
    ev[0].len = fs_text(fin, fin_json);
    g_ws_srv.events = ev;
    g_ws_srv.nevents = 1;
    cph_stt_stream_cfg_defaults(&g_live_cfg);
    d.live_cfg = &g_live_cfg;
    d.live_stream = fs_stream(&g_ws_srv);
    d.rng = test_rng(&g_rng);
    d.live = &g_live;
    memset(&a, 0, sizeof(a));
    a.read = mic_read;
    a.keep = g_keep;
    a.keep_cap = sizeof(g_keep);
    g_mic_pos = 0;
    sk.write = sink_w;
    sk.user = NULL;
    return stream ? cph_dialog_turn_live_stream(&d, &a, ctx, &sk, &g_turn) : cph_dialog_turn_live(&d, &a, ctx, &sk, &g_turn);
}

static void buffered_llm(void)
{
    /* the harness provider set to the buffered (non-SSE) request for the non-streaming entry points */
    static char body[2048], resp[2400];
    cJSON *s = cJSON_CreateString(k_doc3);
    char *esc = cJSON_PrintUnformatted(s);
    size_t n;
    snprintf(body, sizeof(body), "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":%s}],\"stop_reason\":\"end_turn\"}",
             esc);
    cJSON_free(esc);
    cJSON_Delete(s);
    n = (size_t)snprintf(resp, sizeof(resp), "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
                         strlen(body), body);
    memset(g_llm_script, 0, sizeof(g_llm_script));
    g_llm_script[0].bytes = resp;
    g_llm_script[0].len = n;
    fh_init(&g_llm_srv, &g_now, g_llm_script, 1);
    g_llm_srv.read_chunk = 300;
    g_h.providers[0].cfg.stream = false;
}

static void test_null_context_fails_closed(void)
{
    const cph_request_t *rq = NULL;
    static cph_result_t res;
    cph_stream_callbacks_t cb;
    memset(&cb, 0, sizeof(cb));
    /* harness: buffered ask */
    setup(k_doc3, false, 200);
    buffered_llm();
    REQUIRE(cph_harness_ask(&g_h, NULL, "Привет", strlen("Привет"), &res) == CPH_OK);
    CHECK_EQ(res.source, CPH_SRC_LLM);
    CHECK_EQ(res.reply.plan_len, 0);
    CHECK(res.reply.steps_gated == 1);
    /* the same answer with a known state moves */
    setup(k_doc3, false, 200);
    buffered_llm();
    REQUIRE(cph_harness_ask(&g_h, &g_ctx, "Привет", strlen("Привет"), &res) == CPH_OK);
    CHECK_EQ(res.reply.plan_len, 1);
    /* harness: streamed ask */
    setup(k_doc3, false, 200);
    REQUIRE(cph_harness_ask_stream(&g_h, &g_st, NULL, "Привет", strlen("Привет"), &cb, &res) == CPH_OK);
    CHECK_EQ(res.source, CPH_SRC_LLM);
    CHECK_EQ(res.reply.plan_len, 0);
    /* the request itself tells the model that motion is forbidden */
    REQUIRE(cph_harness_build_request(&g_h, 0, NULL, "Привет", strlen("Привет"), &rq) == CPH_OK);
    CHECK(strstr(rq->body, "движение запрещено прошивкой: да") != NULL);
    cph_harness_wipe_secrets(&g_h);
    REQUIRE(cph_harness_build_stream_request(&g_h, 0, NULL, "Привет", strlen("Привет"), &rq) == CPH_OK);
    CHECK(strstr(rq->body, "движение запрещено прошивкой: да") != NULL);
    cph_harness_wipe_secrets(&g_h);
    /* dialogue: REST turn, streaming turn, live turn, live streaming turn */
    setup(k_doc3, false, 200);
    buffered_llm();
    {
        cph_dialog_t d = dialog();
        cph_mem_audio_t mem;
        cph_audio_source_t src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        cph_audio_sink_t sk;
        sk.write = sink_w;
        sk.user = NULL;
        REQUIRE(cph_dialog_turn(&d, &src, 0, NULL, &sk, &g_turn) == CPH_OK);
        CHECK(g_turn.llm_called);
        CHECK_EQ(g_turn.reply->plan_len, 0);
    }
    setup(k_doc3, false, 200);
    REQUIRE(turn(NULL) == CPH_OK);
    CHECK_EQ(g_turn.llm.source, CPH_SRC_LLM);
    CHECK_EQ(g_turn.reply->plan_len, 0);
    setup(k_doc3, false, 200);
    buffered_llm();
    REQUIRE(live_turn(NULL, false) == CPH_OK);
    CHECK(g_turn.llm_called);
    CHECK_EQ(g_turn.reply->plan_len, 0);
    setup(k_doc3, false, 200);
    REQUIRE(live_turn(NULL, true) == CPH_OK);
    CHECK_EQ(g_turn.stt_path, CPH_STT_PATH_LIVE);
    CHECK_EQ(g_turn.llm.source, CPH_SRC_LLM);
    CHECK_EQ(g_turn.reply->plan_len, 0);
    /* and with a context: the live streaming turn releases the motion */
    setup(k_doc3, false, 200);
    REQUIRE(live_turn(&g_ctx, true) == CPH_OK);
    CHECK_EQ(g_turn.reply->plan_len, 1);
}

/* ---- TTS over WebSocket in the streaming turn ---- */

static fake_ws_server_t g_tws_srv;
static cph_tts_ws_t g_tws;
static cph_tts_ws_cfg_t g_tws_cfg;
static uint8_t g_aud_frames[8][20000];
static fs_event_t g_tws_ev[8];
static uint32_t g_rng2 = 9;

static size_t b64enc(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i, o = 0;
    for (i = 0; i + 2 < n; i += 3) {
        uint32_t w = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = t[(w >> 18) & 63u];
        out[o++] = t[(w >> 12) & 63u];
        out[o++] = t[(w >> 6) & 63u];
        out[o++] = t[w & 63u];
    }
    if (n - i == 1) {
        out[o++] = t[(in[i] >> 2) & 63u];
        out[o++] = t[(in[i] << 4) & 63u];
        out[o++] = '=';
        out[o++] = '=';
    } else if (n - i == 2) {
        out[o++] = t[(in[i] >> 2) & 63u];
        out[o++] = t[((in[i] << 4) | (in[i + 1] >> 4)) & 63u];
        out[o++] = t[(in[i + 1] << 2) & 63u];
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static size_t audio_frame(uint8_t *out, size_t bytes, bool final_after)
{
    static char js[16000];
    size_t k = 0, n;
    k += (size_t)snprintf(js + k, sizeof(js) - k, "{\"audio\":\"");
    k += b64enc(g_audio, bytes, js + k);
    k += (size_t)snprintf(js + k, sizeof(js) - k, "\",\"alignment\":null}");
    n = fs_frame(out, 0x81, (const uint8_t *)js, k);
    if (final_after) {
        n += fs_text(out + n, "{\"isFinal\":true}");
    }
    return n;
}

/* the TTS server: 3200 bytes of audio for every flushed text, 1600 + isFinal at the end of input;
 * drop_on: 0 none, 1 drop at the first flush (before audio), 2 drop at the second flush (after audio) */
static void setup_tws(int drop_on)
{
    size_t i;
    fs_init(&g_tws_srv, &g_now);
    memset(g_tws_ev, 0, sizeof(g_tws_ev));
    for (i = 0; i < 6; i++) {
        g_tws_ev[i].trig = FS_ON_TEXT;
        g_tws_ev[i].text_contains = "\"flush\":true";
        g_tws_ev[i].bytes = g_aud_frames[i];
        g_tws_ev[i].len = audio_frame(g_aud_frames[i], 3200, false);
    }
    if (drop_on == 1) {
        g_tws_ev[0].len = 0;
        g_tws_ev[0].drop = true;
    } else if (drop_on == 2) {
        g_tws_ev[1].len = 0;
        g_tws_ev[1].drop = true;
    }
    g_tws_ev[6].trig = FS_ON_TEXT;
    g_tws_ev[6].text_contains = "{\"text\":\"\"}";
    g_tws_ev[6].bytes = g_aud_frames[6];
    g_tws_ev[6].len = audio_frame(g_aud_frames[6], 1600, true);
    /* the end-of-input trigger must not be taken by the flush events: they need "flush" */
    g_tws_srv.events = g_tws_ev;
    g_tws_srv.nevents = 7;
    g_tws_srv.echo_close = true;
    cph_tts_ws_cfg_defaults(&g_tws_cfg);
    g_tws_cfg.api_key = "el-key-0123";
    g_tws_cfg.voice_id = "v1";
}

static cph_status_t turn_ws(const cph_context_t *ctx)
{
    cph_dialog_t d = dialog();
    cph_mem_audio_t mem;
    cph_audio_source_t src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    cph_audio_sink_t sk;
    d.tts_ws_cfg = &g_tws_cfg;
    d.tts_ws_stream = fs_stream(&g_tws_srv);
    d.tts_ws = &g_tws;
    d.rng = test_rng(&g_rng2);
    sk.write = sink_w;
    sk.user = NULL;
    g_sink_bytes = 0;
    return cph_dialog_turn_stream(&d, &src, 0, ctx, &sk, &g_turn);
}

static unsigned count_sub(const char *h, const char *n)
{
    unsigned c = 0;
    while ((h = strstr(h, n)) != NULL) {
        c++;
        h++;
    }
    return c;
}

static void test_ws_tts_turn(void)
{
    setup(k_doc3, false, 1800);
    setup_tws(0);
    REQUIRE(turn_ws(&g_ctx) == CPH_OK);
    CHECK_EQ(g_turn.llm.attempts[0].outcome, CPH_OUT_OK);
    CHECK_EQ(g_turn.reply->plan_len, 1);
    CHECK(g_turn.tts_ws_used);
    CHECK(!g_turn.tts_ws_fallback);
    CHECK_EQ(g_tts_srv.requests, 0);                  /* no HTTP TTS at all */
    CHECK_EQ(g_tws_srv.connects, 1);                  /* ONE socket for the whole reply */
    CHECK_EQ(count_sub(g_tws_srv.texts, "\"flush\":true"), 3); /* three sentences pushed */
    CHECK(strstr(g_tws_srv.texts, "{\"text\":\"Привет, мой дорогой друг! \",\"flush\":true}") != NULL);
    CHECK(strstr(g_tws_srv.texts, "{\"text\":\"\"}") != NULL);
    CHECK_EQ(g_sink_bytes, 3u * 3200u + 1600u);
    CHECK_EQ(g_turn.tts.audio_bytes, 3u * 3200u + 1600u);
    CHECK_EQ(g_tws_srv.client_close_code, 1000);
    CHECK(g_turn.end_to_first_audio_ms > 0);
    CHECK(g_turn.end_to_first_audio_ms < g_turn.stt_ms + g_turn.llm_ms);
    printf("    ws tts: open %u ms, first text -> first audio %u ms, end of speech -> first audio %u ms\n",
           (unsigned)g_turn.tts_ws_open_ms, (unsigned)g_turn.tts_ws_text_to_audio_ms,
           (unsigned)g_turn.end_to_first_audio_ms);
    /* socket drops before any audio: the text goes to HTTP, nothing lost */
    setup(k_doc3, false, 200);
    setup_tws(1);
    REQUIRE(turn_ws(&g_ctx) == CPH_OK);
    CHECK(g_turn.tts_ws_fallback);
    CHECK(g_tts_srv.requests >= 1);
    CHECK_EQ(g_turn.reply->plan_len, 1);
    CHECK(!g_turn.tts_dead);
    CHECK(g_sink_bytes >= 2u * 3200u);
    /* socket drops after audio started: partial voice, never restarted over HTTP */
    setup(k_doc3, false, 200);
    setup_tws(2);
    REQUIRE(turn_ws(&g_ctx) == CPH_OK);
    CHECK(g_turn.tts_dead);
    CHECK(!g_turn.tts_ws_fallback);
    CHECK_EQ(g_tts_srv.requests, 0);
    CHECK(g_sink_bytes > 0 && g_sink_bytes <= 3200u); /* what arrived before the drop, nothing repeated */
    CHECK_EQ(g_sink_bytes % 2u, 0);
    CHECK_EQ(g_turn.llm.attempts[0].outcome, CPH_OUT_OK); /* the LLM answer itself is fine */
    /* the LLM stream dies after sentence 1: the delivered text is still finished over the socket */
    setup(k_doc3, true, 200);
    setup_tws(0);
    REQUIRE(turn_ws(&g_ctx) == CPH_OK);
    CHECK(g_turn.llm.partial);
    CHECK_EQ(g_turn.reply->plan_len, 0);
    CHECK(strstr(g_tws_srv.texts, "{\"text\":\"\"}") != NULL);
    CHECK(g_sink_bytes >= 3200u + 1600u);
}

/* pre-open in a live turn, then the answer is canned (provider error): the socket is closed cleanly
 * without any text - nothing to generate, nothing billed */
static void test_ws_preopen_then_canned(void)
{
    static fs_event_t ev[1];
    static uint8_t fin[1024];
    static const char fin_json[] =
        "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":0.4,\"start\":0.0,\"is_final\":true,"
        "\"speech_final\":true,\"from_finalize\":true,\"channel\":{\"alternatives\":[{\"transcript\":\"Привет!\","
        "\"confidence\":0.95,\"words\":[]}]},\"metadata\":{\"request_id\":\"r\"}}";
    static const char k500[] = "HTTP/1.1 500 Internal\r\nContent-Length: 2\r\n\r\n{}";
    cph_dialog_t d;
    cph_live_audio_t a;
    cph_audio_sink_t sk;
    setup(k_doc3, false, 200);
    memset(g_llm_script, 0, sizeof(g_llm_script));
    g_llm_script[0].bytes = k500;
    g_llm_script[1].bytes = k500;
    fh_init(&g_llm_srv, &g_now, g_llm_script, 2);
    setup_tws(0);
    d = dialog();
    fs_init(&g_ws_srv, &g_now);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "Finalize";
    ev[0].bytes = fin;
    ev[0].len = fs_text(fin, fin_json);
    g_ws_srv.events = ev;
    g_ws_srv.nevents = 1;
    cph_stt_stream_cfg_defaults(&g_live_cfg);
    d.live_cfg = &g_live_cfg;
    d.live_stream = fs_stream(&g_ws_srv);
    d.rng = test_rng(&g_rng);
    d.live = &g_live;
    d.tts_ws_cfg = &g_tws_cfg;
    d.tts_ws_stream = fs_stream(&g_tws_srv);
    d.tts_ws = &g_tws;
    d.tts_ws_preopen = true;
    memset(&a, 0, sizeof(a));
    a.read = mic_read;
    a.keep = g_keep;
    a.keep_cap = sizeof(g_keep);
    g_mic_pos = 0;
    sk.write = sink_w;
    sk.user = NULL;
    g_sink_bytes = 0;
    REQUIRE(cph_dialog_turn_live_stream(&d, &a, &g_ctx, &sk, &g_turn) == CPH_OK);
    CHECK(g_turn.tts_ws_preopened);
    CHECK_EQ(g_turn.llm.source, CPH_SRC_CANNED);
    CHECK_EQ(g_tws_srv.connects, 1);
    CHECK_STR(g_tws_srv.texts, "{\"text\":\" \"}\n{\"text\":\"\"}\n"); /* init + end of input, no text */
    CHECK_EQ(g_tws_srv.client_close_code, 1000);
    CHECK_EQ(g_sink_bytes, 0);
    /* the same with an answer: the handshake happened while the user spoke */
    setup(k_doc3, false, 200);
    setup_tws(0);
    fs_init(&g_ws_srv, &g_now);
    g_ws_srv.events = ev;
    g_ws_srv.nevents = 1;
    d.live_stream = fs_stream(&g_ws_srv);
    d.tts_ws_stream = fs_stream(&g_tws_srv);
    g_tws_srv.connect_delay_ms = 400; /* TCP + TLS + upgrade */
    g_mic_pos = 0;
    REQUIRE(cph_dialog_turn_live_stream(&d, &a, &g_ctx, &sk, &g_turn) == CPH_OK);
    CHECK(g_turn.tts_ws_preopened);
    CHECK(g_turn.tts_ws_open_ms >= 400);
    CHECK(g_turn.tts_ws_used);
    CHECK_EQ(g_turn.reply->plan_len, 1);
    /* the 400 ms are not in end of speech -> first audio (they were spent before the end of speech) */
    printf("    pre-opened ws tts: open %u ms (while the user spoke), end of speech -> first audio %u ms\n",
           (unsigned)g_turn.tts_ws_open_ms, (unsigned)g_turn.end_to_first_audio_ms);
    CHECK(g_turn.end_to_first_audio_ms < g_turn.stt_ms + g_turn.llm_first_segment_ms + 300u);
}

int main(void)
{
    heap_meter_install();
    RUN(test_slow_tts_does_not_fail_llm);
    RUN(test_long_answer_and_turn_deadline);
    RUN(test_partial_over_real_transport);
    RUN(test_null_context_fails_closed);
    RUN(test_ws_tts_turn);
    RUN(test_ws_preopen_then_canned);
    free(g_ws);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_integration");
}
