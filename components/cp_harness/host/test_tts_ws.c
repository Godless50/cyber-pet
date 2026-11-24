/* ElevenLabs TTS over WebSocket (cph_tts_ws) against the scripted fake WebSocket server. */
#include <stdlib.h>

#include "cph_tts_ws.h"
#include "fake_stream.h"
#include "heap_meter.h"
#include "test_util.h"

#define EL_KEY "el-secret-0123456789abcdef"

static uint32_t g_now;
static uint32_t g_rng = 3;
static fake_ws_server_t g_srv;
static cph_tts_ws_t g_s;
static cph_tts_ws_cfg_t g_cfg;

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

static uint8_t g_sink[600000];
static size_t g_sink_len, g_sink_calls, g_sink_odd;
static bool sink_w(void *u, const uint8_t *p, size_t n)
{
    (void)u;
    if (n % 2 != 0) {
        g_sink_odd++;
    }
    if (g_sink_len + n <= sizeof(g_sink)) {
        memcpy(g_sink + g_sink_len, p, n);
    }
    g_sink_len += n;
    g_sink_calls++;
    return true;
}
static cph_audio_sink_t sink(void)
{
    cph_audio_sink_t s;
    cph_audio_sink_init(&s, sink_w, NULL);
    g_sink_len = 0;
    g_sink_calls = 0;
    g_sink_odd = 0;
    return s;
}

static size_t b64(const uint8_t *in, size_t n, char *out)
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
        uint32_t w = (uint32_t)in[i] << 16;
        out[o++] = t[(w >> 18) & 63u];
        out[o++] = t[(w >> 12) & 63u];
        out[o++] = '=';
        out[o++] = '=';
    } else if (n - i == 2) {
        uint32_t w = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = t[(w >> 18) & 63u];
        out[o++] = t[(w >> 12) & 63u];
        out[o++] = t[(w >> 6) & 63u];
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static uint8_t g_pcm[200000];
static char g_json[300000];

/* one AudioOutput message with pcm[off..off+n) plus alignment arrays (skipped by the scanner) */
static size_t audio_msg(uint8_t *frame_out, size_t off, size_t n)
{
    size_t k = 0;
    k += (size_t)snprintf(g_json + k, sizeof(g_json) - k, "{\"audio\":\"");
    k += b64(g_pcm + off, n, g_json + k);
    k += (size_t)snprintf(g_json + k, sizeof(g_json) - k,
                          "\",\"alignment\":{\"chars\":[\"П\",\"р\",\"\\\"\",\"}\"],\"charStartTimesMs\":[0,3,7,9],"
                          "\"charDurationsMs\":[3,4,2,5]},\"normalizedAlignment\":null}");
    return fs_frame(frame_out, 0x81, (const uint8_t *)g_json, k);
}

static void cfg_defaults(void)
{
    cph_tts_ws_cfg_defaults(&g_cfg);
    g_cfg.api_key = EL_KEY;
    g_cfg.voice_id = "JBFqnCBsd6RMkjVDRZzb";
}

static void test_url_and_messages(void)
{
    char path[640], init[512];
    cfg_defaults();
    REQUIRE(cph_tts_ws_build_path(&g_cfg, path, sizeof(path)) == CPH_OK);
    CHECK_STR(path, "/v1/text-to-speech/JBFqnCBsd6RMkjVDRZzb/stream-input?model_id=eleven_flash_v2_5&language_code=ru"
                    "&output_format=pcm_16000&inactivity_timeout=20");
    REQUIRE(cph_tts_ws_build_init(&g_cfg, init, sizeof(init)) > 0);
    CHECK_STR(init, "{\"text\":\" \"}");
    g_cfg.stability = 0.5f;
    g_cfg.similarity_boost = 0.75f;
    g_cfg.speed = 1.1f;
    g_cfg.chunk_schedule[0] = 50;
    g_cfg.chunk_schedule[1] = 120;
    g_cfg.auto_mode = true;
    REQUIRE(cph_tts_ws_build_init(&g_cfg, init, sizeof(init)) > 0);
    CHECK_STR(init, "{\"text\":\" \",\"voice_settings\":{\"stability\":0.50,\"similarity_boost\":0.75,\"speed\":1.10},"
                    "\"generation_config\":{\"chunk_length_schedule\":[50,120]}}");
    REQUIRE(cph_tts_ws_build_path(&g_cfg, path, sizeof(path)) == CPH_OK);
    CHECK(strstr(path, "&auto_mode=true") != NULL);
    /* validation */
    cfg_defaults();
    g_cfg.chunk_schedule[0] = 20; /* 50..500 */
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
    cfg_defaults();
    g_cfg.inactivity_timeout_s = 181; /* max 180 */
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
    cfg_defaults();
    g_cfg.voice_id = "../x";
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
    cfg_defaults();
    g_cfg.format.channels = 8; /* 16-byte frames > carry */
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
    cfg_defaults();
    g_cfg.tls = false; /* key in clear text */
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
    g_cfg.allow_insecure = true;
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_OK);
}

static cph_ws_err_t open_default(void)
{
    return cph_tts_ws_open(&g_s, &g_cfg, fs_stream(&g_srv), test_rng(&g_rng), clock_iface());
}

/* exact handshake and messages; audio across messages and base64 / read boundaries with odd byte counts */
static void test_session_audio(void)
{
    static fs_event_t ev[3];
    static uint8_t f1[80000], f2[80000], fin[64];
    cph_audio_sink_t sk = sink();
    size_t i, n1, n2;
    for (i = 0; i < sizeof(g_pcm); i++) {
        g_pcm[i] = (uint8_t)(i * 7u + 3u);
    }
    cfg_defaults();
    g_now = 1000;
    fs_init(&g_srv, &g_now);
    /* 4001 + 2999 bytes: both odd, the first ends in the middle of a sample */
    n1 = audio_msg(f1, 0, 4001);
    n2 = audio_msg(f2, 4001, 2999);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "\"flush\":true";
    ev[0].bytes = f1;
    ev[0].len = n1;
    ev[1].trig = FS_ON_TEXT;
    ev[1].text_contains = "{\"text\":\"\"}";
    ev[1].bytes = f2;
    ev[1].len = n2;
    g_srv.events = ev;
    g_srv.nevents = 2;
    g_srv.echo_close = true;
    REQUIRE(open_default() == CPH_WS_OK);
    CHECK(strstr(g_srv.request, "GET /v1/text-to-speech/JBFqnCBsd6RMkjVDRZzb/stream-input?model_id=eleven_flash_v2_5"
                                "&language_code=ru&output_format=pcm_16000&inactivity_timeout=20 HTTP/1.1\r\n") != NULL);
    CHECK(strstr(g_srv.request, "xi-api-key: " EL_KEY "\r\n") != NULL);
    {
        bool secret_left = false;
        size_t k;
        for (k = 0; k + 6 < sizeof(g_s.ws.hs); k++) {
            secret_left = secret_left || memcmp(g_s.ws.hs + k, "secret", 6) == 0;
        }
        CHECK(!secret_left); /* the upgrade scratch with the key was wiped */
    }
    CHECK(strncmp(g_srv.texts, "{\"text\":\" \"}\n", 13) == 0);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет, \"мир\"!", strlen("Привет, \"мир\"!"), true) == CPH_WS_OK);
    CHECK(strstr(g_srv.texts, "{\"text\":\"Привет, \\\"мир\\\"! \",\"flush\":true}\n") != NULL);
    while (cph_tts_ws_poll(&g_s, &sk, 50) == CPH_WS_OK) {
    }
    CHECK_EQ(g_s.audio_bytes, 4000); /* the odd last byte waits in the carry */
    CHECK_EQ(cph_tts_ws_finish(&g_s, &sk, 1000), CPH_WS_TIMEOUT); /* no isFinal scripted yet */
    /* again, with isFinal after the second message */
    fs_init(&g_srv, &g_now);
    n2 = audio_msg(f2, 4001, 2999);
    memcpy(f2 + n2, fin, fs_text(fin, "{\"isFinal\":true}"));
    n2 += fs_text(fin, "{\"isFinal\":true}");
    ev[1].len = n2;
    g_srv.events = ev;
    g_srv.nevents = 2;
    g_srv.echo_close = true;
    g_srv.read_chunk = 0; /* pseudo-random 1..64 byte reads */
    sk = sink();
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Раз два", 13, true) == CPH_WS_OK);
    CHECK(strstr(g_srv.texts, "{\"text\":\"Раз два \",\"flush\":true}") != NULL);
    REQUIRE(cph_tts_ws_finish(&g_s, &sk, 5000) == CPH_WS_OK);
    CHECK(strstr(g_srv.texts, "{\"text\":\"\"}") != NULL);
    CHECK(g_s.final_seen);
    CHECK_EQ(g_sink_len, 7000);
    CHECK(memcmp(g_sink, g_pcm, 7000) == 0);
    CHECK_EQ(g_sink_odd, 0);
    CHECK(!g_s.dropped_tail);
    CHECK_EQ(g_srv.client_close_code, 1000);
    CHECK(g_s.first_audio_at >= g_s.first_text_at);
}

/* error message mid-stream; server close with an error code; oversize message */
static void test_errors(void)
{
    static fs_event_t ev[2];
    static uint8_t buf[4096];
    static const char err[] = "{\"message\":\"Invalid voice_id\",\"error\":\"voice_not_found\",\"code\":1008}";
    cph_audio_sink_t sk = sink();
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "flush";
    ev[0].bytes = buf;
    ev[0].len = fs_text(buf, err);
    g_srv.events = ev;
    g_srv.nevents = 1;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 100), CPH_WS_PROTOCOL);
    CHECK(g_s.server_error);
    CHECK(strstr(g_s.error, "Invalid voice_id") != NULL);
    CHECK(!g_s.open);
    /* close 1008 (policy) from the server */
    fs_init(&g_srv, &g_now);
    ev[0].len = fs_frame(buf, 0x88, (const uint8_t *)"\x03\xf0" "inactivity", 12);
    g_srv.events = ev;
    g_srv.nevents = 1;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 100), CPH_WS_CLOSED);
    CHECK_EQ(g_s.ws.close_code, 1008);
    CHECK_EQ(cph_tts_ws_send_text(&g_s, "x", 1, true), CPH_WS_CLOSED);
    /* a message longer than max_message: 1009, the session ends */
    {
        static uint8_t big[20000];
        static char js[17000];
        size_t k;
        memset(js, 'A', sizeof(js));
        memcpy(js, "{\"audio\":\"", 10);
        js[sizeof(js) - 2] = '"';
        js[sizeof(js) - 1] = '}';
        cfg_defaults();
        g_cfg.max_message = 8192;
        fs_init(&g_srv, &g_now);
        k = fs_frame(big, 0x81, (const uint8_t *)js, sizeof(js));
        ev[0].bytes = big;
        ev[0].len = k;
        g_srv.events = ev;
        g_srv.nevents = 1;
        REQUIRE(open_default() == CPH_WS_OK);
        REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
        CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 100), CPH_WS_PROTOCOL);
        CHECK_EQ(g_srv.client_close_code, 1009);
    }
    /* invalid base64 is an error, not noise into the speaker */
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    ev[0].bytes = buf;
    ev[0].len = fs_text(buf, "{\"audio\":\"AAA*AAAA\"}");
    g_srv.events = ev;
    g_srv.nevents = 1;
    sk = sink();
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 100), CPH_WS_PROTOCOL);
}

/* keepalive while the LLM thinks; deadline + slice with a trickling peer and a PONG flood */
static void test_keepalive_and_bounds(void)
{
    static uint8_t pong[16];
    cph_audio_sink_t sk = sink();
    uint32_t t0;
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    REQUIRE(open_default() == CPH_WS_OK);
    g_now += 15001;
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 0), CPH_WS_TIMEOUT);
    CHECK_EQ(g_s.keepalives, 1);
    CHECK(strstr(g_srv.texts, "{\"text\":\" \"}\n{\"text\":\" \"}\n") != NULL);
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 0), CPH_WS_TIMEOUT);
    CHECK_EQ(g_s.keepalives, 1); /* not again until the next interval */
    /* control flood with a slow clock: returns within timeout + one read */
    g_srv.flood = pong;
    g_srv.flood_len = fs_frame(pong, 0x8A, NULL, 0);
    g_srv.flood_max = 100000;
    g_srv.read_chunk = 1;
    g_srv.read_advance_ms = 7;
    t0 = g_now;
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 500), CPH_WS_TIMEOUT);
    CHECK(g_now - t0 <= 500u + 7u);
    CHECK(g_s.open);
}

/* the scanner on its own: every split point; fuzz >= 100k */
static size_t g_dec_len;
static uint8_t g_dec[70000];
static void dec_cb(void *u, const uint8_t *p, size_t n)
{
    (void)u;
    if (g_dec_len + n <= sizeof(g_dec)) {
        memcpy(g_dec + g_dec_len, p, n);
    }
    g_dec_len += n;
}

static void test_scanner(void)
{
    static const char *const cases[] = {
        "{\"audio\":\"AAEC\",\"isFinal\":null}", "{\"isFinal\":true}", "{\"isFinal\": true }",
        "{\"audio\":null,\"isFinal\":true,\"normalizedAlignment\":null}",
        "{\"x\":{\"audio\":\"////\"},\"audio\":\"AAEC\"}", "{\"audio\":\"AA\\/C\"}"};
    cph_tws_scan_t sc;
    size_t i, cut;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t n = strlen(cases[i]);
        for (cut = 0; cut <= n; cut++) {
            g_dec_len = 0;
            cph_tws_scan_init(&sc, dec_cb, NULL);
            cph_tws_scan_feed(&sc, (const uint8_t *)cases[i], cut);
            cph_tws_scan_feed(&sc, (const uint8_t *)cases[i] + cut, n - cut);
            CHECK(cph_tws_scan_finish(&sc));
            if (i == 0 || i == 4) {
                CHECK(g_dec_len == 3 && g_dec[0] == 0 && g_dec[1] == 1 && g_dec[2] == 2);
            }
            CHECK_EQ(sc.is_final, i >= 1 && i <= 3);
        }
    }
    /* padding forms */
    {
        static const char *const pads[] = {"{\"audio\":\"AA==\"}", "{\"audio\":\"AAA=\"}", "{\"audio\":\"A===\"}",
                                           "{\"audio\":\"AA==AAAA\"}", "{\"audio\":\"AAA\"}"};
        static const bool ok[] = {true, true, false, false, false};
        static const size_t len[] = {1, 2, 0, 0, 0};
        for (i = 0; i < 5; i++) {
            g_dec_len = 0;
            cph_tws_scan_init(&sc, dec_cb, NULL);
            cph_tws_scan_feed(&sc, (const uint8_t *)pads[i], strlen(pads[i]));
            CHECK_EQ(cph_tws_scan_finish(&sc), ok[i]);
            if (ok[i]) {
                CHECK_EQ(g_dec_len, len[i]);
            }
        }
    }
    /* differential fuzz: random audio, random JSON around it, random splits; plus mutations */
    {
        uint32_t seed = 11;
        unsigned it, mism = 0;
        static uint8_t raw[3000];
        static char js[8000];
        for (it = 0; it < 120000; it++) {
            size_t n, k = 0, j, pos;
            bool mutated;
            seed = seed * 1103515245u + 12345u;
            n = (seed >> 8) % 1500;
            for (j = 0; j < n; j++) {
                seed = seed * 1103515245u + 12345u;
                raw[j] = (uint8_t)(seed >> 16);
            }
            k += (size_t)snprintf(js + k, sizeof(js) - k, "%s{\"alignment\":{\"chars\":[\"a\",\"\\\"\"]},\"audio\":\"",
                                  (seed & 1u) ? " " : "");
            k += b64(raw, n, js + k);
            k += (size_t)snprintf(js + k, sizeof(js) - k, "\",\"isFinal\":%s}", (seed & 2u) ? "false" : "null");
            mutated = (seed >> 4) % 4 == 0;
            if (mutated) {
                /* mutation: must not crash; result unchecked */
                seed = seed * 1103515245u + 12345u;
                js[(seed >> 8) % k] = (char)(seed >> 3);
            }
            g_dec_len = 0;
            cph_tws_scan_init(&sc, dec_cb, NULL);
            pos = 0;
            while (pos < k) {
                size_t step;
                seed = seed * 1103515245u + 12345u;
                step = 1 + (seed >> 8) % 97;
                if (step > k - pos) {
                    step = k - pos;
                }
                cph_tws_scan_feed(&sc, (const uint8_t *)js + pos, step);
                pos += step;
            }
            if (cph_tws_scan_finish(&sc) && !mutated) {
                if (g_dec_len != n || memcmp(g_dec, raw, n) != 0) {
                    mism++;
                }
            } else if (!mutated) {
                mism++;
            }
        }
        CHECK_EQ(mism, 0);
        printf("    120000 scanner fuzz iterations\n");
    }
}

/* ---- review 3 regressions ---- */

/* #5 (probe p1): a BINARY frame carrying an audio JSON message is ignored (never decoded / played); an
 * audio message that follows a server error message never reaches the sink (detached before the drain) */
static void test_r3_binary_and_error_then_audio(void)
{
    static fs_event_t ev[1];
    static uint8_t buf[2][40000];
    static char js[20000];
    cph_audio_sink_t sk = sink();
    size_t k, n, m;
    int i;
    for (k = 0; k < 3000; k++) {
        g_pcm[k] = (uint8_t)k;
    }
    k = (size_t)snprintf(js, sizeof(js), "{\"audio\":\"");
    k += b64(g_pcm, 3000, js + k);
    k += (size_t)snprintf(js + k, sizeof(js) - k, "\"}");
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    n = fs_frame(buf[0], 0x82, (const uint8_t *)js, k);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_HANDSHAKE;
    ev[0].bytes = buf[0];
    ev[0].len = n;
    g_srv.events = ev;
    g_srv.nevents = 1;
    g_srv.read_chunk = 4096;
    REQUIRE(open_default() == CPH_WS_OK);
    for (i = 0; i < 5; i++) {
        cph_ws_err_t e = cph_tts_ws_poll(&g_s, &sk, 50);
        if (e != CPH_WS_OK && e != CPH_WS_TIMEOUT) {
            break;
        }
    }
    CHECK_EQ(g_sink_len, 0); /* before the fix: 2688 bytes of "binary" audio were played */
    CHECK_EQ(g_s.audio_bytes, 0);
    CHECK_EQ(g_s.binary_ignored, 1);
    CHECK(g_s.open);
    cph_tts_ws_abort(&g_s);
    /* error, then audio in the same read */
    fs_init(&g_srv, &g_now);
    sk = sink();
    n = fs_text(buf[1], "{\"message\":\"quota exceeded\",\"error\":\"quota\"}");
    m = fs_frame(buf[1] + n, 0x81, (const uint8_t *)js, k);
    ev[0].bytes = buf[1];
    ev[0].len = n + m;
    g_srv.events = ev;
    g_srv.nevents = 1;
    g_srv.read_chunk = 4096;
    g_srv.echo_close = true;
    REQUIRE(open_default() == CPH_WS_OK);
    CHECK_EQ(cph_tts_ws_poll(&g_s, &sk, 50), CPH_WS_PROTOCOL);
    CHECK(g_s.server_error);
    CHECK_EQ(g_sink_len, 0); /* before the fix: the audio after the error reached the sink in the drain */
    CHECK(!g_s.open);
}

/* #2 (probe p2): a socket that accepts text and never answers fails first_audio_timeout_ms after the first
 * text (default 2500 ms), not at the reply deadline; a silent socket costs at most that + one slice */
static void test_r3_silent_socket(void)
{
    cph_audio_sink_t sk = sink();
    uint32_t t0;
    cph_ws_err_t e = CPH_WS_OK;
    int i;
    cfg_defaults();
    CHECK_EQ(g_cfg.first_audio_timeout_ms, 2500u);
    fs_init(&g_srv, &g_now);
    g_srv.silent = true;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    t0 = g_now;
    for (i = 0; i < 1000; i++) {
        e = cph_tts_ws_poll(&g_s, &sk, 50);
        if (e != CPH_WS_OK && e != CPH_WS_TIMEOUT) {
            break;
        }
    }
    CHECK_EQ(e, CPH_WS_IO);
    CHECK(g_s.no_audio_in_time);
    CHECK(!g_s.open);
    CHECK(g_now - t0 >= 2500u && g_now - t0 <= 2500u + 50u);
    CHECK(i < 60); /* bounded: no busy loop */
    /* the same through finish(): the cap of the call still wins when it is shorter */
    fs_init(&g_srv, &g_now);
    g_srv.silent = true;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    t0 = g_now;
    CHECK_EQ(cph_tts_ws_finish(&g_s, &sk, 1000), CPH_WS_TIMEOUT);
    CHECK(g_now - t0 <= 1000u + 50u);
    fs_init(&g_srv, &g_now);
    g_srv.silent = true;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    t0 = g_now;
    CHECK_EQ(cph_tts_ws_finish(&g_s, &sk, 20000), CPH_WS_IO);
    CHECK(g_now - t0 <= 2500u + 50u);
    /* validation of the new option */
    cfg_defaults();
    g_cfg.first_audio_timeout_ms = 60001;
    CHECK_EQ(cph_tts_ws_cfg_validate(&g_cfg), CPH_ERR_CONFIG);
}

/* #6: back-pressure. The sink is a 3200-byte queue drained at playback speed (32 B/ms); wait() blocks
 * until it drains. All audio is delivered exactly, nothing is dropped, and the socket is never read
 * while decoded audio is still pending for a full sink. */
static size_t g_q, g_q_cap, g_q_over, g_q_waits;
static unsigned g_gated_reads;
static cph_stream_t g_inner;
static bool q_write(void *u, const uint8_t *p, size_t n)
{
    (void)u;
    if (g_q + n > g_q_cap) {
        g_q_over++; /* the sink was offered more than space() said */
    }
    g_q += n;
    return sink_w(NULL, p, n);
}
static size_t q_space(void *u)
{
    (void)u;
    return g_q < g_q_cap ? g_q_cap - g_q : 0;
}
static bool q_wait(void *u, uint32_t ms)
{
    size_t played = (size_t)ms * 32u;
    (void)u;
    g_q_waits++;
    g_now += ms;
    g_q = g_q > played ? g_q - played : 0;
    return true;
}
static cph_stream_err_t gated_read(void *c, uint8_t *b, size_t cap, size_t *got, uint32_t t)
{
    if (g_s.pend_len >= g_s.frame && q_space(NULL) < g_s.frame) {
        g_gated_reads++; /* a read while the sink is full and audio is pending: no back-pressure */
    }
    return g_inner.read(c, b, cap, got, t);
}

static void test_r3_backpressure(void)
{
    static fs_event_t ev[6];
    static uint8_t f[5][50000], fin[64];
    cph_audio_sink_t sk;
    cph_stream_t st;
    size_t i;
    uint32_t t0;
    for (i = 0; i < sizeof(g_pcm); i++) {
        g_pcm[i] = (uint8_t)(i * 13u + 1u);
    }
    sk = sink();
    sk.write = q_write;
    sk.space = q_space;
    sk.wait = q_wait;
    REQUIRE(cph_audio_sink_valid(&sk));
    g_q = 0;
    g_q_cap = 3200;
    g_q_over = 0;
    g_q_waits = 0;
    g_gated_reads = 0;
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    memset(ev, 0, sizeof(ev));
    for (i = 0; i < 5; i++) {
        ev[i].trig = FS_ON_TEXT;
        ev[i].text_contains = "flush";
        ev[i].bytes = f[i];
        ev[i].len = audio_msg(f[i], i * 32000u, 32000u);
    }
    ev[4].len += fs_text(f[4] + ev[4].len, "{\"isFinal\":true}");
    (void)fin;
    g_srv.events = ev;
    g_srv.nevents = 5;
    g_srv.read_chunk = 4096;
    g_srv.echo_close = true;
    st = fs_stream(&g_srv);
    g_inner = st;
    st.read = gated_read;
    REQUIRE(cph_tts_ws_open(&g_s, &g_cfg, st, test_rng(&g_rng), clock_iface()) == CPH_WS_OK);
    for (i = 0; i < 5; i++) {
        REQUIRE(cph_tts_ws_send_text(&g_s, "Раз.", 7, true) == CPH_WS_OK);
    }
    t0 = g_now;
    REQUIRE(cph_tts_ws_finish(&g_s, &sk, 20000) == CPH_WS_OK);
    CHECK(g_s.final_seen);
    CHECK_EQ(g_sink_len, 160000u);
    CHECK(memcmp(g_sink, g_pcm, 160000u) == 0);
    CHECK_EQ(g_q_over, 0);
    CHECK_EQ(g_s.overflow_dropped, 0);
    CHECK(!g_s.sink_refused);
    CHECK_EQ(g_gated_reads, 0);
    CHECK(g_q_waits > 0);
    /* 5 s of audio through a 0.1 s queue: the session lasts about the playback time */
    CHECK(g_now - t0 >= 4800u && g_now - t0 <= 5200u);
    /* the same with a deadline shorter than the playback: the call returns at its deadline (+ one wait) */
    fs_init(&g_srv, &g_now);
    g_srv.events = ev;
    g_srv.nevents = 5;
    g_srv.read_chunk = 4096;
    g_srv.echo_close = true;
    st = fs_stream(&g_srv);
    g_inner = st;
    st.read = gated_read;
    sk = sink();
    sk.write = q_write;
    sk.space = q_space;
    sk.wait = q_wait;
    g_q = 0;
    REQUIRE(cph_tts_ws_open(&g_s, &g_cfg, st, test_rng(&g_rng), clock_iface()) == CPH_WS_OK);
    for (i = 0; i < 5; i++) {
        REQUIRE(cph_tts_ws_send_text(&g_s, "Раз.", 7, true) == CPH_WS_OK);
    }
    t0 = g_now;
    CHECK_EQ(cph_tts_ws_finish(&g_s, &sk, 1000), CPH_WS_TIMEOUT);
    CHECK(g_now - t0 <= 1000u + 50u);
    CHECK(g_sink_len < 160000u);
    CHECK_EQ(g_gated_reads, 0);
    /* space() without wait(): a full sink at the end drops the rest (partial), immediately */
    fs_init(&g_srv, &g_now);
    g_srv.events = ev;
    g_srv.nevents = 5;
    g_srv.read_chunk = 4096;
    g_srv.echo_close = true;
    sk = sink();
    sk.write = q_write;
    sk.space = q_space;
    g_q = 0;
    REQUIRE(open_default() == CPH_WS_OK);
    for (i = 0; i < 5; i++) {
        REQUIRE(cph_tts_ws_send_text(&g_s, "Раз.", 7, true) == CPH_WS_OK);
    }
    t0 = g_now;
    (void)cph_tts_ws_finish(&g_s, &sk, 5000);
    CHECK(g_s.sink_refused);
    CHECK_EQ(g_sink_len, 3200u);
    CHECK(g_now - t0 <= 100u);
    /* wait without space is not a valid sink */
    sk = sink();
    sk.wait = q_wait;
    CHECK(!cph_audio_sink_valid(&sk));
}

/* #9: a server close 1000 without isFinal is NOT a complete reply */
static void test_r3_close_without_final(void)
{
    static fs_event_t ev[1];
    static uint8_t f[50000];
    cph_audio_sink_t sk = sink();
    size_t n;
    cfg_defaults();
    fs_init(&g_srv, &g_now);
    n = audio_msg(f, 0, 3200);
    n += fs_frame(f + n, 0x88, (const uint8_t *)"\x03\xe8", 2);
    memset(ev, 0, sizeof(ev));
    ev[0].trig = FS_ON_TEXT;
    ev[0].text_contains = "{\"text\":\"\"}";
    ev[0].bytes = f;
    ev[0].len = n;
    g_srv.events = ev;
    g_srv.nevents = 1;
    g_srv.read_chunk = 4096;
    REQUIRE(open_default() == CPH_WS_OK);
    REQUIRE(cph_tts_ws_send_text(&g_s, "Привет", 12, true) == CPH_WS_OK);
    CHECK_EQ(cph_tts_ws_finish(&g_s, &sk, 5000), CPH_WS_CLOSED);
    CHECK(!g_s.final_seen);
    CHECK_EQ(g_s.ws.close_code, 1000);
    CHECK_EQ(g_sink_len, 3200u); /* the audio that came is played; the caller marks the reply partial */
}

int main(void)
{
    heap_meter_install();
    RUN(test_url_and_messages);
    RUN(test_session_audio);
    RUN(test_errors);
    RUN(test_keepalive_and_bounds);
    RUN(test_scanner);
    RUN(test_r3_binary_and_error_then_audio);
    RUN(test_r3_silent_socket);
    RUN(test_r3_backpressure);
    RUN(test_r3_close_without_final);
    CHECK_EQ(heap_meter_live_blocks(), 0);
    return test_summary("test_tts_ws");
}
