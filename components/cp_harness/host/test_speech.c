/* STT (Deepgram REST), TTS (ElevenLabs streaming), dialogue turns (REST and live) with fakes. */
#include <stdlib.h>

#include "cJSON.h"
#include "cph_dialog.h"
#include "cph_internal.h"
#include "cph_utf8.h"
#include "fake_stream.h"
#include "fake_transport.h"
#include "heap_meter.h"
#include "test_util.h"

/* a known robot state (on the floor, motion allowed); NULL means "unknown" = motion inhibited */
static cph_context_t g_ctx_known;

#define DG_KEY "dg-secret-0123456789abcdef"
#define EL_KEY "el-secret-fedcba9876543210"

static const char k_dg_ok[] =
    "{\"metadata\":{\"transaction_key\":\"deprecated\",\"request_id\":\"5d7b0a9e-1111-2222-3333-444455556666\","
    "\"sha256\":\"abc\",\"created\":\"2026-11-24T10:00:00.000Z\",\"duration\":2.4,\"channels\":1,"
    "\"models\":[\"nova-3\"],\"model_info\":{}},\"results\":{\"channels\":[{\"alternatives\":[{\"transcript\":"
    "\"Привет, робот! Как дела?\",\"confidence\":0.97,\"words\":[{\"word\":\"привет\",\"start\":0.1,\"end\":0.5,"
    "\"confidence\":0.99,\"punctuated_word\":\"Привет,\"}]}]}]}}";
static const char k_dg_empty[] =
    "{\"metadata\":{\"request_id\":\"r\",\"duration\":1.0,\"channels\":1},\"results\":{\"channels\":[{\"alternatives\":"
    "[{\"transcript\":\"\",\"confidence\":0.0,\"words\":[]}]}]}}";
static const char k_dg_err_legacy[] =
    "{\"err_code\":\"INVALID_AUTH\",\"err_msg\":\"Invalid credentials. dg-secret-0123456789abcdef\",\"request_id\":\"x\"}";
static const char k_dg_err_modern[] =
    "{\"category\":\"INVALID_QUERY_PARAMETER\",\"message\":\"model not available for language\",\"details\":\"ru\"}";

#define REPLY_ESC                                                                                                    \
    "{\\\"mood\\\":\\\"happy\\\",\\\"eye_color_hex\\\":\\\"#FFD030\\\",\\\"local_sfx\\\":\\\"giggle\\\","             \
    "\\\"speech_ru\\\":\\\"Привет!\\\",\\\"motion_plan\\\":[{\\\"action\\\":\\\"pet_wiggle\\\",\\\"param\\\":2,"         \
    "\\\"duration_ms\\\":600}],\\\"thought\\\":\\\"t\\\"}"
static const char k_llm_ok[] =
    "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":\"" REPLY_ESC "\"}],\"stop_reason\":\"end_turn\","
    "\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}";
static const char k_llm_silent[] =
    "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":\"{\\\"speech_ru\\\":\\\"\\\",\\\"local_sfx\\\":"
    "\\\"purr\\\"}\"}],\"stop_reason\":\"end_turn\"}";
static const char k_el_422[] =
    "{\"detail\":[{\"loc\":[\"body\",\"model_id\"],\"msg\":\"model not found\",\"type\":\"value_error\"}]}";
static const char k_el_401[] = "{\"detail\":{\"status\":\"invalid_api_key\",\"message\":\"Invalid API key\"}}";

static fake_net_t g_net;
static cph_stt_t g_stt;
static cph_tts_t g_tts;
static cph_harness_t g_h;
static char *g_ws;
static uint8_t g_pcm[32000];   /* 1 s of audio */
static uint8_t g_tts_audio[6401]; /* odd length on purpose */
static uint8_t g_sink[65536];
static size_t g_sink_len, g_sink_calls;
static int g_sink_odd_writes;
static bool g_sink_refuse;

static bool sink_write(void *user, const uint8_t *pcm, size_t len)
{
    (void)user;
    if (g_sink_refuse) {
        return false;
    }
    if (len % 2 != 0) {
        g_sink_odd_writes++;
    }
    if (g_sink_len + len <= sizeof(g_sink)) {
        memcpy(g_sink + g_sink_len, pcm, len);
    }
    g_sink_len += len;
    g_sink_calls++;
    return true;
}

static cph_audio_sink_t sink(void)
{
    cph_audio_sink_t s;
    cph_audio_sink_init(&s, sink_write, NULL);
    g_sink_len = 0;
    g_sink_calls = 0;
    g_sink_odd_writes = 0;
    g_sink_refuse = false;
    return s;
}

static void setup(const fake_step_t *steps, size_t n, const fake_extra_t *extras)
{
    cph_stt_cfg_t sc;
    cph_tts_cfg_t tc;
    size_t i;
    fake_init(&g_net, steps, n);
    g_net.extras = extras;
    cph_stt_cfg_defaults(&sc);
    sc.api_key = DG_KEY;
    if (cph_stt_init(&g_stt, &cph_stt_deepgram, &sc, fake_transport(&g_net), fake_clock(&g_net), 7000) != CPH_OK) {
        fprintf(stderr, "stt init failed\n");
    }
    cph_tts_cfg_defaults(&tc);
    tc.api_key = EL_KEY;
    tc.voice_id = "JBFqnCBsd6RMkjVDRZzb";
    if (cph_tts_init(&g_tts, &cph_tts_elevenlabs, &tc, fake_transport(&g_net), fake_clock(&g_net), 20000) != CPH_OK) {
        fprintf(stderr, "tts init failed\n");
    }
    for (i = 0; i < sizeof(g_pcm); i++) {
        g_pcm[i] = (uint8_t)(i * 13u);
    }
    for (i = 0; i < sizeof(g_tts_audio); i++) {
        g_tts_audio[i] = (uint8_t)(i * 7u + 1u);
    }
}

static const char *hdr(const char *name)
{
    return fake_header(&g_net, name);
}

/* ---- WAV ---- */

static void test_wav(void)
{
    uint8_t h[44], file[100];
    cph_pcm_format_t f = cph_pcm_default(), g;
    size_t off, len;
    CHECK_EQ(cph_wav_header(h, f, 32000), 44);
    CHECK(memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVEfmt ", 8) == 0 && memcmp(h + 36, "data", 4) == 0);
    CHECK_EQ(h[24] | (h[25] << 8), 16000);
    CHECK_EQ(h[28] | (h[29] << 8), 32000 & 0xFFFF);
    memcpy(file, h, 44);
    memset(file + 44, 1, 56);
    file[40] = 56;
    file[41] = file[42] = file[43] = 0;
    REQUIRE(cph_wav_parse(file, 100, &g, &off, &len));
    CHECK_EQ(off, 44);
    CHECK_EQ(len, 56);
    CHECK_EQ(g.sample_rate, 16000);
    CHECK_EQ(g.channels, 1);
    CHECK_EQ(g.bits, 16);
    file[20] = 3; /* float format */
    CHECK(!cph_wav_parse(file, 100, &g, &off, &len));
    CHECK(!cph_wav_parse((const uint8_t *)"RIFX", 4, &g, &off, &len));
    CHECK_EQ(cph_pcm_ms(f, 32000), 1000);
    f.bits = 12;
    CHECK_EQ(cph_wav_header(h, f, 10), 0);
}

/* ---- STT ---- */

static void test_stt_request_and_success(void)
{
    static const fake_step_t s[] = {{CPH_TR_OK, 200, k_dg_ok, 800, 0}};
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_stt_result_t r;
    size_t i;
    setup(s, 1, NULL);
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
    CHECK_EQ(r.outcome, CPH_OUT_OK);
    CHECK_STR(r.text, "Привет, робот! Как дела?");
    CHECK_EQ(r.confidence_permille, 970);
    CHECK_EQ(r.audio_ms, 2400);
    CHECK_EQ(r.model_index, 0);
    CHECK_STR(r.model, "nova-3");
    CHECK_EQ(r.attempt_count, 1);
    CHECK_EQ(r.attempts[0].latency_ms, 800);
    CHECK_STR(g_net.url, "https://api.deepgram.com/v1/listen?model=nova-3&language=ru&smart_format=true&punctuate=true");
    CHECK_STR(hdr("Authorization"), "Token " DG_KEY);
    CHECK_STR(hdr("Content-Type"), "application/octet-stream");
    /* body = 44-byte WAV header + PCM, pulled in odd-sized pieces */
    CHECK_EQ(g_net.body_len, 44 + sizeof(g_pcm));
    CHECK(memcmp(g_net.body, "RIFF", 4) == 0);
    CHECK(memcmp(g_net.body + 44, g_pcm, sizeof(g_pcm)) == 0);
    CHECK(strstr(g_net.url, "secret") == NULL);
    /* key wiped after the call */
    for (i = 0; i < sizeof(g_stt.auth); i++) {
        CHECK(g_stt.auth[i] == 0);
    }
    /* raw container adds the format parameters */
    {
        cph_stt_cfg_t c;
        const cph_request_t *rq;
        cph_stt_cfg_defaults(&c);
        c.container = CPH_STT_CONTAINER_RAW;
        c.language = "ru-RU";
        c.extra_query = "numerals=true";
        REQUIRE(cph_stt_init(&g_stt, &cph_stt_deepgram, &c, fake_transport(&g_net), fake_clock(&g_net), 7000) == CPH_OK);
        REQUIRE(cph_stt_build_request(&g_stt, 1, 100, &rq) == CPH_OK);
        CHECK_STR(rq->url, "https://api.deepgram.com/v1/listen?model=nova-2&language=ru-RU&smart_format=true&punctuate="
                           "true&encoding=linear16&sample_rate=16000&channels=1&numerals=true");
        CHECK_EQ(rq->header_count, 1); /* keyless: no Authorization */
    }
}

static void test_stt_responses_and_chain(void)
{
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_stt_result_t r;
    /* empty transcript is OK (dialog maps it to "not heard") */
    {
        static const fake_step_t s[] = {{CPH_TR_OK, 200, k_dg_empty, 100, 0}};
        setup(s, 1, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(r.outcome, CPH_OUT_OK);
        CHECK_EQ(r.text_len, 0);
    }
    /* 5xx on nova-3 -> nova-2 (max_attempts 1), body replayed from the start */
    {
        static const fake_step_t s[] = {{CPH_TR_OK, 503, "{}", 100, 0}, {CPH_TR_OK, 200, k_dg_ok, 100, 0}};
        setup(s, 2, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(r.outcome, CPH_OUT_OK);
        CHECK_EQ(r.model_index, 1);
        CHECK(strstr(g_net.urls_by_call[1], "?model=nova-2&language=ru") != NULL);
        CHECK(memcmp(g_net.body + 44, g_pcm, sizeof(g_pcm)) == 0);
        CHECK_EQ(r.attempts[0].outcome, CPH_OUT_HTTP_SERVER);
    }
    /* timeout -> next model; modern error body parsed */
    {
        static const fake_step_t s[] = {{CPH_TR_OK, 200, k_dg_ok, 99999, 0}, {CPH_TR_OK, 400, k_dg_err_modern, 50, 0}};
        setup(s, 2, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(r.attempts[0].outcome, CPH_OUT_TIMEOUT);
        CHECK_EQ(g_net.timeouts[0], 6000);
        CHECK_EQ(g_net.timeouts[1], 1000); /* deadline 7000 - 6000 */
        CHECK_EQ(r.attempts[1].outcome, CPH_OUT_HTTP_REQUEST);
        CHECK_STR(r.attempts[1].error_type, "INVALID_QUERY_PARAMETER");
        CHECK_EQ(r.outcome, CPH_OUT_HTTP_REQUEST);
        CHECK_EQ(r.model_index, -1);
    }
    /* 401 stops the chain (same key for every model); key echoed in the message is redacted */
    {
        static const fake_step_t s[] = {{CPH_TR_OK, 401, k_dg_err_legacy, 50, 0}, {CPH_TR_OK, 200, k_dg_ok, 50, 0}};
        setup(s, 2, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(g_net.calls, 1);
        CHECK_EQ(r.outcome, CPH_OUT_HTTP_AUTH);
        CHECK_STR(r.attempts[0].error_type, "INVALID_AUTH");
    }
    /* network error, malformed / invalid-UTF-8 bodies, missing path */
    {
        static const fake_step_t s[] = {{CPH_TR_CONNECT, 0, NULL, 10, 0},
                                        {CPH_TR_OK, 200, "{\"results\":{\"channels\":[{\"alternatives\":[{\"transcript\":\"\xC0\x80\"}]}]}}", 10, 0}};
        setup(s, 2, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(r.attempts[0].outcome, CPH_OUT_NETWORK);
        CHECK_EQ(r.attempts[1].outcome, CPH_OUT_PROTOCOL);
        CHECK_EQ(r.outcome, CPH_OUT_PROTOCOL);
    }
    {
        static const fake_step_t s[] = {{CPH_TR_OK, 200, "{\"results\":{}}", 10, 0}, {CPH_TR_OK, 200, "<html>", 10, 0}};
        setup(s, 2, NULL);
        src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
        REQUIRE(cph_stt_transcribe(&g_stt, &src, &r) == CPH_OK);
        CHECK_EQ(r.attempts[0].outcome, CPH_OUT_PROTOCOL);
        CHECK_EQ(r.attempts[1].outcome, CPH_OUT_PROTOCOL);
    }
    /* input validation */
    setup(NULL, 0, NULL);
    src = cph_mem_audio_source(&mem, g_pcm, 0);
    CHECK_EQ(cph_stt_transcribe(&g_stt, &src, &r), CPH_ERR_INPUT);
    src = cph_mem_audio_source(&mem, g_pcm, 3); /* not whole frames */
    CHECK_EQ(cph_stt_transcribe(&g_stt, &src, &r), CPH_ERR_INPUT);
    /* config validation */
    {
        cph_stt_cfg_t c;
        cph_stt_cfg_defaults(&c);
        c.base_url = "http://api.deepgram.com";
        CHECK_EQ(cph_stt_init(&g_stt, &cph_stt_deepgram, &c, fake_transport(&g_net), fake_clock(&g_net), 7000), CPH_ERR_CONFIG);
        cph_stt_cfg_defaults(&c);
        c.api_key = "a\nb";
        CHECK_EQ(cph_stt_init(&g_stt, &cph_stt_deepgram, &c, fake_transport(&g_net), fake_clock(&g_net), 7000), CPH_ERR_CONFIG);
        cph_stt_cfg_defaults(&c);
        c.model_count = 0;
        CHECK_EQ(cph_stt_init(&g_stt, &cph_stt_deepgram, &c, fake_transport(&g_net), fake_clock(&g_net), 7000), CPH_ERR_CONFIG);
        CHECK(cph_stt_adapter_find("deepgram") == &cph_stt_deepgram);
        CHECK(cph_stt_adapter_find("whisper") == NULL);
    }
}

static void test_stt_fuzz(void)
{
    static char buf[4096], text[CPH_TRANSCRIPT_MAX_BYTES + 1];
    uint32_t seed = 4242;
    unsigned it, ok = 0;
    cph_stt_cfg_t c;
    cph_stt_cfg_defaults(&c);
    c.api_key = DG_KEY;
    for (it = 0; it < 120000u; it++) {
        const char *s = (it & 1u) ? k_dg_ok : k_dg_err_legacy;
        size_t len = strlen(s), k;
        cph_stt_parse_t pr;
        memcpy(buf, s, len);
        for (k = 0; k < 1 + test_rand(&seed) % 4u && len > 0; k++) {
            size_t pos = test_rand(&seed) % len;
            if (test_rand(&seed) % 3u == 0) {
                len = pos;
            } else {
                buf[pos] = (char)test_rand(&seed);
            }
        }
        memset(&pr, 0, sizeof(pr));
        pr.text = text;
        pr.text_cap = sizeof(text);
        cph_stt_deepgram.parse_response(&c, (it % 5u) ? 200 : 401, buf, len, &pr);
        if (pr.outcome == CPH_OUT_OK) {
            ok++;
            CHECK(pr.text_len == strlen(pr.text));
            CHECK(cph_utf8_valid(pr.text, pr.text_len, NULL) || pr.text_len == 0);
            CHECK(pr.confidence_permille <= 1000);
        }
        CHECK(strstr(pr.error_message, "0123456789") == NULL);
        if (heap_meter_live_blocks() != 0) {
            CHECK(0);
            break;
        }
    }
    printf("    120000 STT parser fuzz iterations, %u parsed OK\n", ok);
    CHECK(ok > 100);
}

/* ---- TTS ---- */

static void test_tts_request(void)
{
    static const char hostile[] = "Привет! \"}],\"model_id\":\"evil\" \n\t\\ ок";
    const cph_request_t *rq;
    cJSON *b;
    setup(NULL, 0, NULL);
    REQUIRE(cph_tts_build_request(&g_tts, 0, hostile, strlen(hostile), &rq) == CPH_OK);
    CHECK_STR(rq->url, "https://api.elevenlabs.io/v1/text-to-speech/JBFqnCBsd6RMkjVDRZzb/stream?output_format=pcm_16000");
    CHECK(rq->headers[1].secret);
    CHECK_STR(rq->headers[1].name, "xi-api-key");
    CHECK_STR(rq->headers[1].value, EL_KEY);
    CHECK(strstr(rq->body, "secret") == NULL);
    b = cJSON_Parse(rq->body);
    REQUIRE(b != NULL);
    CHECK_STR(cJSON_GetObjectItemCaseSensitive(b, "text")->valuestring, hostile);
    CHECK_STR(cJSON_GetObjectItemCaseSensitive(b, "model_id")->valuestring, "eleven_flash_v2_5");
    CHECK_STR(cJSON_GetObjectItemCaseSensitive(b, "language_code")->valuestring, "ru");
    CHECK(cJSON_GetObjectItemCaseSensitive(b, "voice_settings") == NULL);
    CHECK_EQ(cJSON_GetArraySize(b), 3);
    cJSON_Delete(b);
    cph_tts_wipe_secrets(&g_tts);
    /* multilingual_v2: language_code not sent (docs: not supported for multilingual_v2 models) */
    REQUIRE(cph_tts_build_request(&g_tts, 1, "x", 1, &rq) == CPH_OK);
    b = cJSON_Parse(rq->body);
    REQUIRE(b != NULL);
    CHECK_STR(cJSON_GetObjectItemCaseSensitive(b, "model_id")->valuestring, "eleven_multilingual_v2");
    CHECK(cJSON_GetObjectItemCaseSensitive(b, "language_code") == NULL);
    cJSON_Delete(b);
    /* voice settings, latency and extra fields */
    {
        cph_tts_cfg_t c;
        cph_tts_cfg_defaults(&c);
        c.voice_id = "voice/../x";
        c.stability_pct = 50;
        c.similarity_pct = 75;
        c.speed_pct = 110;
        c.use_speaker_boost = 1;
        c.optimize_streaming_latency = 3;
        c.extra_body_json = "{\"seed\":7,\"apply_text_normalization\":\"auto\"}";
        REQUIRE(cph_tts_init(&g_tts, &cph_tts_elevenlabs, &c, fake_transport(&g_net), fake_clock(&g_net), 20000) == CPH_OK);
        REQUIRE(cph_tts_build_request(&g_tts, 0, "x", 1, &rq) == CPH_OK);
        CHECK_STR(rq->url, "https://api.elevenlabs.io/v1/text-to-speech/voice%2F..%2Fx/stream?output_format="
                           "pcm_16000&optimize_streaming_latency=3");
        b = cJSON_Parse(rq->body);
        REQUIRE(b != NULL);
        {
            const cJSON *vs = cJSON_GetObjectItemCaseSensitive(b, "voice_settings");
            CHECK(cJSON_GetObjectItemCaseSensitive(vs, "stability")->valuedouble == 0.5);
            CHECK(cJSON_GetObjectItemCaseSensitive(vs, "similarity_boost")->valuedouble == 0.75);
            CHECK(cJSON_GetObjectItemCaseSensitive(vs, "speed")->valuedouble == 1.1);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(vs, "use_speaker_boost")));
            CHECK(cJSON_GetObjectItemCaseSensitive(vs, "style") == NULL);
        }
        CHECK_EQ(cJSON_GetObjectItemCaseSensitive(b, "seed")->valuedouble, 7);
        cJSON_Delete(b);
    }
    /* text validation */
    setup(NULL, 0, NULL);
    {
        cph_tts_result_t r;
        cph_audio_sink_t sk = sink();
        char big[1100];
        memset(big, 'a', sizeof(big));
        CHECK_EQ(cph_tts_speak(&g_tts, "", 0, &sk, &r), CPH_ERR_INPUT);
        CHECK_EQ(cph_tts_speak(&g_tts, "\xFF", 1, &sk, &r), CPH_ERR_INPUT);
        CHECK_EQ(cph_tts_speak(&g_tts, big, sizeof(big), &sk, &r), CPH_ERR_INPUT);
        CHECK_EQ(g_net.calls, 0);
    }
}

static void test_tts_streaming_chunks(void)
{
    size_t chunk;
    for (chunk = 0; chunk <= 9; chunk++) {
        fake_step_t s[1];
        fake_extra_t x[1];
        cph_tts_result_t r;
        cph_audio_sink_t sk;
        s[0].err = CPH_TR_OK;
        s[0].status = 200;
        s[0].body = (const char *)g_tts_audio;
        s[0].elapsed_ms = 300;
        s[0].retry_after_ms = 0;
        x[0].body_len = sizeof(g_tts_audio);
        x[0].chunk = chunk; /* 0 = one block, else pseudo-random 1..2*chunk byte pieces incl. odd ones */
        x[0].fail_after_bytes = 0;
        setup(s, 1, x);
        sk = sink();
        REQUIRE(cph_tts_speak(&g_tts, "Привет!", strlen("Привет!"), &sk, &r) == CPH_OK);
        CHECK_EQ(r.outcome, CPH_OUT_OK);
        CHECK_EQ(g_sink_odd_writes, 0);                 /* never half a sample */
        CHECK_EQ(g_sink_len, sizeof(g_tts_audio) - 1);  /* trailing odd byte dropped */
        CHECK(r.dropped_tail);
        CHECK(memcmp(g_sink, g_tts_audio, g_sink_len) == 0);
        CHECK_EQ(r.audio_bytes, g_sink_len);
        CHECK_EQ(r.model_index, 0);
        if (chunk > 0) {
            CHECK(g_net.chunks_delivered > 1);
        }
    }
}

static void test_tts_failures(void)
{
    fake_step_t s[3];
    fake_extra_t x[3];
    cph_tts_result_t r;
    cph_audio_sink_t sk;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    /* 422 on flash -> multilingual succeeds */
    s[0].err = CPH_TR_OK;
    s[0].status = 422;
    s[0].body = k_el_422;
    s[0].elapsed_ms = 50;
    s[1].err = CPH_TR_OK;
    s[1].status = 200;
    s[1].body = (const char *)g_tts_audio;
    s[1].elapsed_ms = 200;
    x[1].body_len = 3200;
    x[1].chunk = 5;
    setup(s, 2, x);
    sk = sink();
    REQUIRE(cph_tts_speak(&g_tts, "да", 4, &sk, &r) == CPH_OK);
    CHECK_EQ(r.outcome, CPH_OUT_OK);
    CHECK_EQ(r.model_index, 1);
    CHECK_STR(r.model, "eleven_multilingual_v2");
    CHECK_EQ(r.attempts[0].outcome, CPH_OUT_HTTP_REQUEST);
    CHECK_STR(r.attempts[0].error_type, "value_error");
    CHECK_STR(r.error_message, "model not found");
    CHECK_EQ(g_sink_len, 3200);
    /* failure mid-stream: partial, no second model (would repeat the start) */
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = (const char *)g_tts_audio;
    x[0].body_len = 3200;
    x[0].chunk = 3;
    x[0].fail_after_bytes = 1001;
    setup(s, 2, x);
    sk = sink();
    REQUIRE(cph_tts_speak(&g_tts, "да", 4, &sk, &r) == CPH_OK);
    CHECK_EQ(g_net.calls, 1);
    CHECK(r.partial);
    CHECK_EQ(r.outcome, CPH_OUT_NETWORK);
    CHECK_EQ(g_sink_len, 1000);
    CHECK_EQ(g_sink_odd_writes, 0);
    /* 401 stops; error parsed; key redacted */
    memset(x, 0, sizeof(x));
    s[0].status = 401;
    s[0].body = k_el_401;
    setup(s, 2, x);
    sk = sink();
    REQUIRE(cph_tts_speak(&g_tts, "да", 4, &sk, &r) == CPH_OK);
    CHECK_EQ(g_net.calls, 1);
    CHECK_EQ(r.outcome, CPH_OUT_HTTP_AUTH);
    CHECK_STR(r.attempts[0].error_type, "invalid_api_key");
    CHECK_EQ(g_sink_len, 0);
    /* 2xx without audio -> PROTOCOL -> next model; timeout -> next model */
    s[0].status = 200;
    s[0].body = NULL;
    s[1].err = CPH_TR_OK;
    s[1].status = 200;
    s[1].body = NULL;
    s[1].elapsed_ms = 99999;
    setup(s, 2, x);
    sk = sink();
    REQUIRE(cph_tts_speak(&g_tts, "да", 4, &sk, &r) == CPH_OK);
    CHECK_EQ(r.attempts[0].outcome, CPH_OUT_PROTOCOL);
    CHECK_EQ(r.attempts[1].outcome, CPH_OUT_TIMEOUT);
    CHECK_EQ(r.audio_bytes, 0);
    /* the sink refusing audio stops the stream */
    s[0].status = 200;
    s[0].body = (const char *)g_tts_audio;
    s[0].elapsed_ms = 10;
    x[0].body_len = 3200;
    x[0].chunk = 100;
    setup(s, 2, x);
    sk = sink();
    g_sink_refuse = true;
    REQUIRE(cph_tts_speak(&g_tts, "да", 4, &sk, &r) == CPH_OK);
    CHECK_EQ(g_net.calls, 1);
    CHECK_EQ(r.outcome, CPH_OUT_BUILD_ERROR);
}

/* ---- dialogue (REST) ---- */

static void harness_setup(void)
{
    static cph_provider_t ps[1];
    cph_harness_config_t c;
    cph_provider_cfg_defaults(&ps[0].cfg);
    ps[0].adapter = &cph_adapter_anthropic;
    ps[0].cfg.name = "claude";
    ps[0].cfg.base_url = "https://api.anthropic.com";
    ps[0].cfg.model = "claude-haiku-5-5";
    ps[0].cfg.api_key = "sk-ant-x0123456789";
    cph_harness_config_defaults(&c);
    c.providers = ps;
    c.provider_count = 1;
    c.transport = fake_transport(&g_net);
    c.clock = fake_clock(&g_net);
    c.workspace_bytes = cph_harness_workspace_size(&c);
    if (g_ws == NULL) {
        g_ws = (char *)malloc(c.workspace_bytes);
    }
    c.workspace = g_ws;
    if (cph_harness_init(&g_h, &c) != CPH_OK) {
        fprintf(stderr, "harness init failed\n");
    }
}

static cph_dialog_t dialog(void)
{
    cph_dialog_t d;
    cph_dialog_init(&d);
    d.stt = &g_stt;
    d.llm = &g_h;
    d.tts = &g_tts;
    d.clock = fake_clock(&g_net);
    return d;
}

static void test_dialog_rest(void)
{
    fake_step_t s[3];
    fake_extra_t x[3];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_audio_sink_t sk;
    uint32_t speech_end;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = k_dg_ok;
    s[0].elapsed_ms = 400;
    s[1].status = 200;
    s[1].body = k_llm_ok;
    s[1].elapsed_ms = 900;
    s[2].status = 200;
    s[2].body = (const char *)g_tts_audio;
    s[2].elapsed_ms = 250;
    x[2].body_len = 3200;
    x[2].chunk = 7;
    setup(s, 3, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    sk = sink();
    speech_end = g_net.now - 100; /* VAD detected the end 100 ms before the call */
    REQUIRE(cph_dialog_turn(&d, &src, speech_end, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NONE);
    CHECK_STR(r.stt.text, "Привет, робот! Как дела?");
    CHECK(r.llm_called && r.tts_called);
    CHECK_STR(r.reply->speech, "Привет!");
    CHECK_EQ(r.reply->plan_len, 1);
    CHECK_EQ(r.stt_ms, 500);
    CHECK_EQ(r.llm_ms, 900);
    CHECK_EQ(r.tts_ttfb_ms, 250); /* fake delivers after its elapsed time */
    CHECK_EQ(r.end_to_first_audio_ms, 100 + 400 + 900 + 250);
    CHECK_EQ(g_sink_len, 3200);
    /* the transcript went to the LLM as the user turn */
    CHECK(strstr(g_net.urls_by_call[1], "anthropic") != NULL);
}

static void test_dialog_fallbacks(void)
{
    fake_step_t s[3];
    fake_extra_t x[3];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_audio_sink_t sk;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    /* empty transcript -> NOT_HEARD, LLM not called */
    s[0].status = 200;
    s[0].body = k_dg_empty;
    setup(s, 1, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    sk = sink();
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NOT_HEARD);
    CHECK(!r.llm_called);
    CHECK_EQ(g_net.calls, 1);
    CHECK_EQ(r.reply->mood, CPH_MOOD_CURIOUS);
    /* STT fails on both models -> NOT_HEARD */
    s[0].status = 500;
    s[0].body = "{}";
    s[1].status = 500;
    s[1].body = "{}";
    setup(s, 2, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NOT_HEARD);
    CHECK_EQ(r.stt.attempt_count, 2);
    /* LLM exhausted -> its canned phrase, no TTS */
    s[0].status = 200;
    s[0].body = k_dg_ok;
    s[1].status = 401;
    s[1].body = "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"x\"}}";
    setup(s, 2, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK(r.llm_called);
    CHECK(!r.tts_called);
    CHECK_EQ(r.canned, CPH_CANNED_BROKEN);
    /* TTS fails before any audio -> NO_VOICE, the reply (mood, motions) is kept */
    s[1].status = 200;
    s[1].body = k_llm_ok;
    s[2].status = 401;
    s[2].body = k_el_401;
    setup(s, 3, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    sk = sink();
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NO_VOICE);
    CHECK_EQ(r.reply->mood, CPH_MOOD_HAPPY);
    CHECK_EQ(r.reply->plan_len, 1);
    CHECK_EQ(r.end_to_first_audio_ms, 0);
    /* silent reply: no TTS, no canned phrase */
    s[1].body = k_llm_silent;
    setup(s, 2, x);
    harness_setup();
    d = dialog();
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NONE);
    CHECK(!r.tts_called);
    CHECK_EQ(r.reply->sfx, CPH_SFX_PURR);
}

/* ---- dialogue (live) ---- */

static fake_ws_server_t g_srv;
static cph_stt_stream_t g_live;
static uint8_t g_keep[64000];
static uint32_t g_rng = 77;
typedef struct {
    size_t pos, len, step;
    int events;
    int finals;
} live_src_t;

static size_t live_read(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *eos)
{
    live_src_t *ls = (live_src_t *)user;
    size_t n = ls->len - ls->pos;
    (void)timeout_ms;
    if (n > ls->step) {
        n = ls->step;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, g_pcm + ls->pos, n);
    ls->pos += n;
    g_net.now += 100; /* real-time pacing: 100 ms per 3200 bytes */
    *eos = ls->pos >= ls->len;
    return n;
}

static void live_event(void *user, const cph_stt_event_t *ev)
{
    live_src_t *ls = (live_src_t *)user;
    ls->events++;
    if (ev->type == CPH_SE_FINAL) {
        ls->finals++;
    }
}

static uint8_t g_script[8192];

static size_t script_frames(uint8_t *out, const char *const *json, size_t n)
{
    size_t i, len = 0;
    for (i = 0; i < n; i++) {
        len += fs_text(out + len, json[i]);
    }
    return len;
}

static const char *const k_interim[] = {
    "{\"type\":\"SpeechStarted\",\"channel\":[0],\"timestamp\":0.1}",
    "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":0.5,\"start\":0.0,\"is_final\":false,"
    "\"speech_final\":false,\"channel\":{\"alternatives\":[{\"transcript\":\"привет\",\"confidence\":0.6,\"words\":[]}]},"
    "\"metadata\":{\"request_id\":\"r\"}}",
    "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":0.6,\"start\":0.0,\"is_final\":true,"
    "\"speech_final\":false,\"channel\":{\"alternatives\":[{\"transcript\":\"Привет,\",\"confidence\":0.9,\"words\":[]}]},"
    "\"metadata\":{\"request_id\":\"r\"}}"};
static const char *const k_final[] = {
    "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":0.4,\"start\":0.6,\"is_final\":true,"
    "\"speech_final\":true,\"from_finalize\":true,\"channel\":{\"alternatives\":[{\"transcript\":\"робот!\","
    "\"confidence\":0.95,\"words\":[]}]},\"metadata\":{\"request_id\":\"r\"}}",
    "{\"type\":\"UtteranceEnd\",\"channel\":[0,1],\"last_word_end\":1.0}"};
static const char *const k_meta[] = {
    "{\"type\":\"Metadata\",\"transaction_key\":\"t\",\"request_id\":\"r\",\"created\":\"c\",\"duration\":1.0,\"channels\":1}"};

static cph_stt_stream_cfg_t g_live_cfg;

static cph_dialog_t live_dialog(void)
{
    cph_dialog_t d = dialog();
    cph_stt_stream_cfg_defaults(&g_live_cfg);
    g_live_cfg.api_key = DG_KEY;
    d.live_cfg = &g_live_cfg;
    d.live_stream = fs_stream(&g_srv);
    d.rng = test_rng(&g_rng);
    d.live = &g_live;
    return d;
}

static cph_live_audio_t live_audio(live_src_t *ls)
{
    cph_live_audio_t a;
    cph_live_audio_init(&a);
    memset(ls, 0, sizeof(*ls));
    ls->len = sizeof(g_pcm);
    ls->step = 3200;
    a.read = live_read;
    a.user = ls;
    a.keep = g_keep;
    a.keep_cap = sizeof(g_keep);
    a.on_event = live_event;
    a.event_user = ls;
    return a;
}

static void test_dialog_live_session(void)
{
    static fs_event_t ev[3];
    static uint8_t meta[512];
    fake_step_t s[2];
    fake_extra_t x[2];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    live_src_t ls;
    cph_live_audio_t a;
    cph_audio_sink_t sk;
    size_t n1, n2;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = k_llm_ok;
    s[0].elapsed_ms = 700;
    s[1].status = 200;
    s[1].body = (const char *)g_tts_audio;
    s[1].elapsed_ms = 200;
    x[1].body_len = 3200;
    setup(s, 2, x);
    harness_setup();
    fs_init(&g_srv, &g_net.now);
    n1 = script_frames(g_script, k_interim, 3);
    n2 = script_frames(g_script + n1, k_final, 2);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_AFTER_AUDIO;
    ev[0].audio_bytes = 16000;
    ev[0].bytes = g_script;
    ev[0].len = n1;
    ev[1].trig = FS_ON_TEXT;
    ev[1].text_contains = "\"Finalize\"";
    ev[1].bytes = g_script + n1;
    ev[1].len = n2;
    ev[2].trig = FS_ON_TEXT;
    ev[2].text_contains = "\"CloseStream\"";
    ev[2].bytes = meta;
    ev[2].len = script_frames(meta, k_meta, 1);
    g_srv.events = ev;
    g_srv.nevents = 3;
    d = live_dialog();
    a = live_audio(&ls);
    sk = sink();
    REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.stt_path, CPH_STT_PATH_LIVE);
    CHECK_STR(r.stt.text, "Привет, робот!");
    CHECK_EQ(r.canned, CPH_CANNED_NONE);
    CHECK(g_live.finalize_confirmed);
    CHECK_EQ(r.live_finals, 2);
    CHECK_EQ(r.live_interims, 1);
    CHECK(ls.events >= 5);
    CHECK_EQ(g_srv.audio_bytes, sizeof(g_pcm));
    CHECK(memcmp(g_srv.audio, g_pcm, sizeof(g_pcm)) == 0);
    CHECK(g_srv.mask_ok);
    CHECK(strstr(g_srv.texts, "{\"type\":\"Finalize\"}\n{\"type\":\"CloseStream\"}\n") != NULL);
    CHECK(strstr(g_srv.request, "GET /v1/listen?model=nova-3&language=ru&encoding=linear16&sample_rate=16000&channels=1&"
                                "interim_results=true&endpointing=300&utterance_end_ms=1000&vad_events=true&smart_format="
                                "true&punctuate=true HTTP/1.1\r\n") != NULL);
    CHECK(strstr(g_srv.request, "Authorization: Token " DG_KEY "\r\n") != NULL);
    CHECK_EQ(g_srv.client_close_code, 1000);
    CHECK_EQ(r.stt_ms, 0); /* scripted server answers instantly on the fake clock */
    CHECK_EQ(r.end_to_first_audio_ms, 700 + 200);
    CHECK_EQ(g_sink_len, 3200);
    /* no REST call was made: only LLM + TTS on the HTTP transport */
    CHECK_EQ(g_net.calls, 2);
}

static void test_dialog_live_drop_reconnect_and_rest(void)
{
    static fs_event_t ev[2];
    fake_step_t s[3];
    fake_extra_t x[3];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    live_src_t ls;
    cph_live_audio_t a;
    cph_audio_sink_t sk;
    static uint8_t fin[2048];
    /* drop once mid-utterance -> reconnect, the kept audio is re-sent, finals come on the new socket */
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = k_llm_silent;
    setup(s, 1, x);
    harness_setup();
    fs_init(&g_srv, &g_net.now);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_AFTER_AUDIO;
    ev[0].audio_bytes = 9600;
    ev[0].drop = true;
    ev[1].trig = FS_ON_TEXT;
    ev[1].text_contains = "Finalize";
    ev[1].bytes = fin;
    ev[1].len = script_frames(fin, k_final, 1);
    g_srv.events = ev;
    g_srv.nevents = 2;
    d = live_dialog();
    a = live_audio(&ls);
    sk = sink();
    REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.live_reconnects, 1);
    CHECK_EQ(r.stt_path, CPH_STT_PATH_LIVE_RECONNECTED);
    CHECK_STR(r.stt.text, "робот!");
    CHECK_EQ(g_srv.connects, 2);
    CHECK(g_srv.audio_bytes > sizeof(g_pcm)); /* re-sent prefix + rest */
    /* second drop -> REST fallback with the kept audio */
    {
        static fs_event_t ev2[2];
        memset(ev2, 0, sizeof(ev2));
        ev2[0].trig = FS_AFTER_AUDIO;
        ev2[0].audio_bytes = 6400;
        ev2[0].drop = true;
        ev2[1].trig = FS_AFTER_AUDIO;
        ev2[1].audio_bytes = 12800;
        ev2[1].drop = true;
        memset(s, 0, sizeof(s));
        s[0].status = 200;
        s[0].body = k_dg_ok;
        s[0].elapsed_ms = 300;
        s[1].status = 200;
        s[1].body = k_llm_silent;
        setup(s, 2, x);
        harness_setup();
        fs_init(&g_srv, &g_net.now);
        g_srv.events = ev2;
        g_srv.nevents = 2;
        d = live_dialog();
        a = live_audio(&ls);
        REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
        CHECK_EQ(r.stt_path, CPH_STT_PATH_REST_FALLBACK);
        CHECK_STR(r.stt.text, "Привет, робот! Как дела?");
        CHECK_EQ(g_net.body_lens[0], 44 + sizeof(g_pcm)); /* the whole utterance went to REST */
        CHECK(strstr(g_net.urls_by_call[0], "api.deepgram.com/v1/listen") != NULL);
        CHECK_EQ(r.stt_ms, 300);
    }
    /* socket cannot be opened at all (twice) -> REST */
    memset(s, 0, sizeof(s));
    s[0].status = 200;
    s[0].body = k_dg_ok;
    s[1].status = 200;
    s[1].body = k_llm_silent;
    setup(s, 2, x);
    harness_setup();
    fs_init(&g_srv, &g_net.now);
    g_srv.connect_failures = 2;
    d = live_dialog();
    a = live_audio(&ls);
    REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(g_srv.connects, 2);
    CHECK_EQ(r.stt_path, CPH_STT_PATH_REST_FALLBACK);
    CHECK(r.llm_called);
    /* handshake refused (401) and REST also fails -> NOT_HEARD */
    memset(s, 0, sizeof(s));
    s[0].status = 401;
    s[0].body = k_dg_err_legacy;
    setup(s, 1, x);
    harness_setup();
    fs_init(&g_srv, &g_net.now);
    g_srv.handshake_override = "HTTP/1.1 401 Unauthorized\r\n\r\n";
    d = live_dialog();
    a = live_audio(&ls);
    REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.canned, CPH_CANNED_NOT_HEARD);
    CHECK(!r.llm_called);
}

static void test_live_finalize_deadline(void)
{
    /* server never answers Finalize: finish ends at finalize_timeout_ms, transcript from earlier finals */
    static fs_event_t ev[1];
    static uint8_t fr[2048];
    cph_stt_event_t e;
    uint32_t t0;
    fs_init(&g_srv, &g_net.now);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_AFTER_AUDIO;
    ev[0].audio_bytes = 3200;
    ev[0].bytes = fr;
    ev[0].len = script_frames(fr, k_interim, 3);
    g_srv.events = ev;
    g_srv.nevents = 1;
    g_srv.echo_close = true;
    cph_stt_stream_cfg_defaults(&g_live_cfg);
    REQUIRE(cph_stt_stream_open(&g_live, &g_live_cfg, fs_stream(&g_srv), test_rng(&g_rng), fake_clock(&g_net)) == CPH_WS_OK);
    REQUIRE(cph_stt_stream_feed(&g_live, g_pcm, 3200) == CPH_WS_OK);
    while (cph_stt_stream_poll(&g_live, 10, &e) == CPH_WS_OK) {
    }
    CHECK_EQ(g_live.finals, 1);
    t0 = g_net.now;
    CHECK_EQ(cph_stt_stream_finish(&g_live, NULL, NULL), CPH_WS_OK);
    CHECK(!g_live.finalize_confirmed);
    CHECK_STR(g_live.final_text, "Привет,");
    CHECK(g_net.now - t0 >= g_live_cfg.finalize_timeout_ms);
    CHECK(g_net.now - t0 <= g_live_cfg.finalize_timeout_ms + 1100);
    /* audio sent, nothing ever recognised, no confirmation -> TIMEOUT (caller falls back to REST) */
    fs_init(&g_srv, &g_net.now);
    REQUIRE(cph_stt_stream_open(&g_live, &g_live_cfg, fs_stream(&g_srv), test_rng(&g_rng), fake_clock(&g_net)) == CPH_WS_OK);
    REQUIRE(cph_stt_stream_feed(&g_live, g_pcm, 3200) == CPH_WS_OK);
    CHECK_EQ(cph_stt_stream_finish(&g_live, NULL, NULL), CPH_WS_TIMEOUT);
    /* KeepAlive while idle; server Error message ends finish with PROTOCOL */
    {
        static fs_event_t ev2[1];
        static uint8_t er[512];
        static const char *const err[] = {"{\"type\":\"Error\",\"variant\":\"x\",\"description\":\"bad audio\"}"};
        fs_init(&g_srv, &g_net.now);
        memset(ev2, 0, sizeof(ev2));
        ev2[0].trig = FS_ON_TEXT;
        ev2[0].text_contains = "Finalize";
        ev2[0].bytes = er;
        ev2[0].len = script_frames(er, err, 1);
        g_srv.events = ev2;
        g_srv.nevents = 1;
        REQUIRE(cph_stt_stream_open(&g_live, &g_live_cfg, fs_stream(&g_srv), test_rng(&g_rng), fake_clock(&g_net)) == CPH_WS_OK);
        g_net.now += 5000;
        CHECK_EQ(cph_stt_stream_poll(&g_live, 0, &e), CPH_WS_TIMEOUT);
        CHECK_EQ(g_live.keepalives, 1);
        CHECK(strstr(g_srv.texts, "{\"type\":\"KeepAlive\"}") != NULL);
        CHECK_EQ(cph_stt_stream_finish(&g_live, NULL, NULL), CPH_WS_PROTOCOL);
    }
    /* feed rules */
    CHECK_EQ(cph_stt_stream_feed(&g_live, g_pcm, 3), CPH_WS_BAD_ARG);
    CHECK_EQ(cph_stt_stream_feed(&g_live, g_pcm, 2), CPH_WS_CLOSED);
}

/* ---- review regressions ---- */

/* Review #4: a frame bigger than the 8-byte carry (8 ch x 16 bit = 16 bytes, 2 ch x 32 bit) overflowed
 * cph_tts_t.carry with hostile chunk sizes. Now refused at init; supported multi-byte frames keep whole
 * frames across arbitrary chunks. */
static size_t g_frame_bad;
static bool frame4_write(void *user, const uint8_t *pcm, size_t len)
{
    (void)user;
    if (len % 4 != 0) {
        g_frame_bad++;
    }
    if (g_sink_len + len <= sizeof(g_sink)) {
        memcpy(g_sink + g_sink_len, pcm, len);
    }
    g_sink_len += len;
    return true;
}

static void test_tts_frame_carry_bound(void)
{
    cph_tts_cfg_t tc;
    cph_tts_t t;
    size_t chunk;
    fake_step_t s[1];
    fake_extra_t x[1];
    cph_tts_cfg_defaults(&tc);
    tc.api_key = EL_KEY;
    tc.voice_id = "JBFqnCBsd6RMkjVDRZzb";
    fake_init(&g_net, NULL, 0);
    tc.format.channels = 8; /* 16-byte frames */
    CHECK_EQ(cph_tts_init(&t, &cph_tts_elevenlabs, &tc, fake_transport(&g_net), fake_clock(&g_net), 20000),
             CPH_ERR_CONFIG);
    tc.format.channels = 2;
    tc.format.bits = 32; /* 8-byte frames: the largest that fits */
    CHECK_EQ(cph_tts_init(&t, &cph_tts_elevenlabs, &tc, fake_transport(&g_net), fake_clock(&g_net), 20000), CPH_OK);
    tc.format.channels = 3; /* 12-byte frames */
    CHECK_EQ(cph_tts_init(&t, &cph_tts_elevenlabs, &tc, fake_transport(&g_net), fake_clock(&g_net), 20000),
             CPH_ERR_CONFIG);
    tc.format.channels = 2;
    tc.format.bits = 16; /* 4-byte frames, hostile chunking */
    for (chunk = 1; chunk <= 9; chunk++) {
        cph_tts_result_t r;
        cph_audio_sink_t sk;
        memset(s, 0, sizeof(s));
        memset(x, 0, sizeof(x));
        s[0].status = 200;
        s[0].body = (const char *)g_tts_audio;
        x[0].body_len = sizeof(g_tts_audio); /* 6401 = 1600 frames + 1 byte */
        x[0].chunk = chunk;
        fake_init(&g_net, s, 1);
        g_net.extras = x;
        REQUIRE(cph_tts_init(&t, &cph_tts_elevenlabs, &tc, fake_transport(&g_net), fake_clock(&g_net), 20000) == CPH_OK);
        cph_audio_sink_init(&sk, frame4_write, NULL);
        g_sink_len = 0;
        g_frame_bad = 0;
        REQUIRE(cph_tts_speak(&t, "Привет!", strlen("Привет!"), &sk, &r) == CPH_OK);
        CHECK_EQ(r.outcome, CPH_OUT_OK);
        CHECK_EQ(g_frame_bad, 0);
        CHECK_EQ(g_sink_len, 6400);
        CHECK(memcmp(g_sink, g_tts_audio, 6400) == 0);
        CHECK(r.dropped_tail);
    }
}

/* Review #10a/#10b: no key in clear text unless allowed; feed(NULL) is a BAD_ARG, not a NULL dereference */
static void test_live_insecure_and_null(void)
{
    cph_stt_stream_cfg_t c;
    cph_stt_stream_cfg_defaults(&c);
    c.api_key = DG_KEY;
    c.tls = false;
    CHECK_EQ(cph_stt_stream_cfg_validate(&c), CPH_ERR_CONFIG);
    fs_init(&g_srv, &g_net.now);
    CHECK_EQ(cph_stt_stream_open(&g_live, &c, fs_stream(&g_srv), test_rng(&g_rng), fake_clock(&g_net)), CPH_WS_BAD_ARG);
    CHECK_EQ(g_srv.connects, 0); /* nothing was sent anywhere */
    c.allow_insecure = true;
    CHECK_EQ(cph_stt_stream_cfg_validate(&c), CPH_OK);
    c.api_key = "";
    c.allow_insecure = false;
    CHECK_EQ(cph_stt_stream_cfg_validate(&c), CPH_OK); /* local mock without a key */
    CHECK_EQ(cph_stt_stream_feed(NULL, g_pcm, 2), CPH_WS_BAD_ARG);
    CHECK_EQ(cph_stt_stream_feed(NULL, NULL, 0), CPH_WS_BAD_ARG);
}

/* Review #6 (feed contract): a peer that does not accept data -> feed returns TIMEOUT ("busy") within
 * write_timeout + one slice, the session stays open and the audio can be fed again later. */
static void test_live_feed_busy(void)
{
    cph_stt_stream_cfg_t c;
    uint32_t t0;
    cph_stt_stream_cfg_defaults(&c);
    fs_init(&g_srv, &g_net.now);
    REQUIRE(cph_stt_stream_open(&g_live, &c, fs_stream(&g_srv), test_rng(&g_rng), fake_clock(&g_net)) == CPH_WS_OK);
    g_srv.write_block = true;
    t0 = g_net.now;
    /* review 3 #8: no retryable "busy" any more - the session is closed, the dialogue reconnects / goes REST */
    CHECK_EQ(cph_stt_stream_feed(&g_live, g_pcm, 3200), CPH_WS_IO);
    CHECK(g_net.now - t0 <= c.write_timeout_ms + 200u);
    CHECK(!g_live.open);
    CHECK(cph_stt_stream_feed(&g_live, g_pcm, 3200) != CPH_WS_OK);
    cph_stt_stream_abort(&g_live);
}

/* Review #10g: a long final Results message (word timings, ~1800 JSON values, ~25 KB) is parsed - before,
 * the 1024-value DOM cap rejected it and the final words were silently lost. A message we cannot parse at
 * all becomes CPH_SE_ERROR -> the turn goes to REST once, no reconnect loop. */
static char g_long[34000];
static size_t long_results(char *out, size_t cap, unsigned words, bool deep)
{
    size_t n = 0;
    unsigned i;
    n += (size_t)snprintf(out + n, cap - n,
                          "{\"type\":\"Results\",\"channel_index\":[0,1],\"duration\":9.0,\"start\":0.0,\"is_final\":true,"
                          "\"speech_final\":true,\"from_finalize\":true,\"channel\":{\"alternatives\":[{\"transcript\":"
                          "\"Привет, робот!\",\"confidence\":0.9,\"words\":[");
    for (i = 0; i < words; i++) {
        n += (size_t)snprintf(out + n, cap - n,
                              "%s{\"word\":\"w%u\",\"start\":%u.01,\"end\":%u.02,\"confidence\":0.99,\"punctuated_word\":"
                              "\"w%u\"}",
                              i == 0 ? "" : ",", i, i, i, i);
    }
    n += (size_t)snprintf(out + n, cap - n, "]}]},\"metadata\":{\"request_id\":\"r\"}");
    if (deep) {
        n += (size_t)snprintf(out + n, cap - n, ",\"x\":[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]");
    }
    n += (size_t)snprintf(out + n, cap - n, "}");
    return n;
}

static void test_live_long_results(void)
{
    static cph_stt_event_t ev;
    size_t n = long_results(g_long, sizeof(g_long), 300, false);
    CHECK(n > 20000 && n < CPH_WS_MAX_MESSAGE_BYTES);
    REQUIRE(cph_deepgram_live_parse(g_long, n, &ev));
    CHECK_EQ(ev.type, CPH_SE_FINAL);
    CHECK_STR(ev.text, "Привет, робот!");
    n = long_results(g_long, sizeof(g_long), 10, true);
    REQUIRE(cph_deepgram_live_parse(g_long, n, &ev));
    CHECK_EQ(ev.type, CPH_SE_ERROR);
    /* in a turn: the unreadable message ends the live path, REST gives the transcript, one connect only */
    {
        static fs_event_t fev[1];
        static uint8_t fr[34100];
        fake_step_t s[2];
        fake_extra_t x[2];
        cph_dialog_t d;
        static cph_dialog_result_t r;
        live_src_t ls;
        cph_live_audio_t a;
        cph_audio_sink_t sk;
        memset(s, 0, sizeof(s));
        memset(x, 0, sizeof(x));
        s[0].status = 200;
        s[0].body = k_dg_ok;
        s[1].status = 200;
        s[1].body = k_llm_silent;
        setup(s, 2, x);
        harness_setup();
        fs_init(&g_srv, &g_net.now);
        memset(fev, 0, sizeof(fev));
        fev[0].trig = FS_AFTER_AUDIO;
        fev[0].audio_bytes = 6400;
        fev[0].bytes = fr;
        fev[0].len = fs_text(fr, g_long);
        g_srv.events = fev;
        g_srv.nevents = 1;
        d = live_dialog();
        a = live_audio(&ls);
        sk = sink();
        REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
        CHECK_EQ(r.stt_path, CPH_STT_PATH_REST_FALLBACK);
        CHECK_STR(r.stt.text, "Привет, робот! Как дела?");
        CHECK_EQ(g_srv.connects, 1);
        CHECK_EQ(r.live_reconnects, 0);
        CHECK_EQ(g_net.body_lens[0], 44 + sizeof(g_pcm));
    }
}

/* Review #10f: audio recorded while the socket is being connected is not lost. Capture runs on the clock
 * (32 bytes per ms); connecting takes 800 ms; the source is a queue, so the first read returns what was
 * recorded meanwhile and the server receives the utterance from its very first sample. */
typedef struct {
    uint32_t t0;
    size_t pos;
} rec_src_t;

static size_t rec_read(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *eos)
{
    rec_src_t *rs = (rec_src_t *)user;
    size_t recorded = (size_t)(g_net.now - rs->t0) * 32u, n;
    if (recorded > sizeof(g_pcm)) {
        recorded = sizeof(g_pcm);
    }
    n = recorded - rs->pos;
    if (n == 0) {
        g_net.now += timeout_ms; /* wait for the microphone */
        *eos = rs->pos >= sizeof(g_pcm);
        return 0;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, g_pcm + rs->pos, n);
    rs->pos += n;
    *eos = rs->pos >= sizeof(g_pcm);
    return n;
}

static void test_live_audio_during_connect(void)
{
    static fs_event_t ev[1];
    static uint8_t fin[2048];
    fake_step_t s[1];
    fake_extra_t x[1];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    rec_src_t rs;
    cph_live_audio_t a;
    cph_audio_sink_t sk;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = k_llm_silent;
    setup(s, 1, x);
    harness_setup();
    fs_init(&g_srv, &g_net.now);
    g_srv.connect_delay_ms = 800;
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "Finalize";
    ev[0].bytes = fin;
    ev[0].len = script_frames(fin, k_final, 1);
    g_srv.events = ev;
    g_srv.nevents = 1;
    d = live_dialog();
    cph_live_audio_init(&a);
    rs.t0 = g_net.now; /* the user starts speaking as the turn starts */
    rs.pos = 0;
    a.read = rec_read;
    a.user = &rs;
    a.keep = g_keep;
    a.keep_cap = sizeof(g_keep);
    sk = sink();
    REQUIRE(cph_dialog_turn_live(&d, &a, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_EQ(r.stt_path, CPH_STT_PATH_LIVE);
    CHECK_EQ(g_srv.audio_bytes, sizeof(g_pcm));
    CHECK(memcmp(g_srv.audio, g_pcm, sizeof(g_pcm)) == 0); /* starts with the first sample */
    CHECK_STR(r.stt.text, "робот!");
}

/* Review #3 (mapping): an internal harness error (here: an uninitialised harness -> CPH_ERR_ARG; in the
 * reported case CPH_ERR_NO_SPACE) after a good transcript is "broken", not "I did not hear you". */
static void test_dialog_internal_error_is_broken(void)
{
    static cph_harness_t dead;
    fake_step_t s[1];
    fake_extra_t x[1];
    cph_dialog_t d;
    static cph_dialog_result_t r;
    cph_mem_audio_t mem;
    cph_audio_source_t src;
    cph_audio_sink_t sk;
    memset(s, 0, sizeof(s));
    memset(x, 0, sizeof(x));
    s[0].status = 200;
    s[0].body = k_dg_ok;
    setup(s, 1, x);
    memset(&dead, 0, sizeof(dead));
    d = dialog();
    d.llm = &dead;
    src = cph_mem_audio_source(&mem, g_pcm, sizeof(g_pcm));
    sk = sink();
    REQUIRE(cph_dialog_turn(&d, &src, 0, &g_ctx_known, &sk, &r) == CPH_OK);
    CHECK_STR(r.stt.text, "Привет, робот! Как дела?");
    CHECK_EQ(r.canned, CPH_CANNED_BROKEN);
}

int main(void)
{
    heap_meter_install();
    g_ctx_known = cph_context_default();
    RUN(test_wav);
    RUN(test_stt_request_and_success);
    RUN(test_stt_responses_and_chain);
    RUN(test_stt_fuzz);
    RUN(test_tts_request);
    RUN(test_tts_streaming_chunks);
    RUN(test_tts_failures);
    RUN(test_tts_frame_carry_bound);
    RUN(test_dialog_rest);
    RUN(test_dialog_fallbacks);
    RUN(test_dialog_internal_error_is_broken);
    RUN(test_dialog_live_session);
    RUN(test_dialog_live_drop_reconnect_and_rest);
    RUN(test_live_finalize_deadline);
    RUN(test_live_insecure_and_null);
    RUN(test_live_feed_busy);
    RUN(test_live_long_results);
    RUN(test_live_audio_during_connect);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    free(g_ws);
    return test_summary("test_speech");
}
