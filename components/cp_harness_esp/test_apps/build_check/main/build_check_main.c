/*
 * Build check for the AI harness on ESP-IDF: wires the LLM chain, Deepgram STT (REST + live WebSocket),
 * ElevenLabs TTS and the streaming dialogue turn to the cph_http1 / esp-tls transports (one for LLM +
 * STT, a second one for TTS: the streaming turn synthesises segments while the LLM stream is open), the
 * esp-tls stream and the hardware RNG, and links everything. The turn runs in its own task with
 * CPH_TURN_TASK_STACK bytes of stack (see README "Стек задачи"). It does not bring up a network (Wi-Fi
 * on the P4 needs esp_hosted, out of scope): `s_network_ready` stays false, so the request paths are
 * compiled and linked but not executed; the app only reports the memory layout and the stack high-water
 * mark.
 */
#include <stdio.h>
#include <string.h>

#include "cph_dialog.h"
#include "cph_esp_stream.h"
#include "cph_esp_transport.h"
#include "cph_harness.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Worst case measured with stack_check.py on the ESP build (core chain incl. two nested TLS calls of the
 * streaming turn) plus margin; see components/cp_harness/README.md "Стек задачи". */
#define CPH_TURN_TASK_STACK (24 * 1024)

static const char *TAG = "cph_check";

/* In firmware the keys come from encrypted NVS / flash (ADR-017); never hard-code real keys. */
static const char k_key_placeholder[] = "REPLACE_ME";

static volatile bool s_network_ready = false;

typedef struct {
    cph_harness_t harness;
    cph_esp_transport_t transport;     /* LLM + STT REST */
    cph_esp_transport_t tts_transport; /* TTS: a second connection, used while the LLM stream is open */
    cph_esp_stream_t stream;           /* live STT WebSocket (no DNS state inside: may be freed any time) */
    cph_esp_stream_t tts_stream;       /* TTS WebSocket (ElevenLabs stream-input) */
    cph_tts_ws_t tts_ws;
    cph_tts_ws_cfg_t tts_ws_cfg;
    cph_stream_state_t stream_state;
    cph_context_t ctx;                 /* robot state for the turn (lifted, inhibited, battery, ...) */
    cph_stt_t stt;
    cph_tts_t tts;
    cph_stt_stream_t live;
    cph_stt_stream_cfg_t live_cfg;
    cph_dialog_result_t turn;
    uint8_t keep[16000 * 2 * 15]; /* 15 s of 16 kHz mono PCM16 for reconnect / REST fallback */
} app_state_t;

static void *big_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p != NULL ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}

static bool speaker_write(void *user, const uint8_t *pcm, size_t len)
{
    (void)user;
    (void)pcm;
    (void)len; /* would go to the I2S task queue */
    return true;
}

static size_t mic_read(void *user, uint8_t *buf, size_t cap, uint32_t timeout_ms, bool *eos)
{
    (void)user;
    (void)buf;
    (void)cap;
    (void)timeout_ms;
    *eos = true; /* would come from the microphone task + VAD */
    return 0;
}

static void turn_task(void *arg)
{
    cph_provider_t providers[2];
    cph_harness_config_t hc;
    cph_esp_transport_config_t tc;
    cph_stt_cfg_t sc;
    cph_tts_cfg_t ttc;
    cph_status_t st;
    size_t ws_size;
    void *ws;
    app_state_t *a = (app_state_t *)big_alloc(sizeof(app_state_t));
    (void)arg;
    if (a == NULL) {
        ESP_LOGE(TAG, "no memory for %u bytes of state", (unsigned)sizeof(app_state_t));
        vTaskDelete(NULL);
        return;
    }
    memset(a, 0, sizeof(*a));

    cph_provider_cfg_defaults(&providers[0].cfg);
    providers[0].adapter = &cph_adapter_anthropic;
    providers[0].cfg.name = "claude";
    providers[0].cfg.base_url = "https://api.anthropic.com";
    providers[0].cfg.model = "claude-haiku-5-5";
    providers[0].cfg.api_key = k_key_placeholder;
    cph_provider_cfg_defaults(&providers[1].cfg);
    providers[1].adapter = &cph_adapter_openai_compat;
    providers[1].cfg.name = "deepseek";
    providers[1].cfg.base_url = "https://api.deepseek.com";
    providers[1].cfg.model = "deepseek-chat";
    providers[1].cfg.api_key = k_key_placeholder;

    cph_esp_transport_config_defaults(&tc);
    if (cph_esp_transport_init(&a->transport, &tc) != ESP_OK || cph_esp_transport_init(&a->tts_transport, &tc) != ESP_OK) {
        ESP_LOGE(TAG, "transport init failed");
        heap_caps_free(a);
        vTaskDelete(NULL);
        return;
    }
    cph_esp_stream_init(&a->stream);
    cph_esp_stream_init(&a->tts_stream);
    cph_tts_ws_cfg_defaults(&a->tts_ws_cfg);
    a->tts_ws_cfg.api_key = k_key_placeholder;
    a->tts_ws_cfg.voice_id = "VOICE_ID_FROM_ELEVENLABS";
    cph_harness_config_defaults(&hc);
    hc.providers = providers;
    hc.provider_count = 2;
    hc.transport = cph_esp_transport_iface(&a->transport);
    hc.clock = cph_esp_clock();
    ws_size = cph_harness_workspace_size(&hc);
    ws = big_alloc(ws_size);
    if (ws == NULL) {
        ESP_LOGE(TAG, "no memory for the %u byte workspace", (unsigned)ws_size);
        heap_caps_free(a);
        vTaskDelete(NULL);
        return;
    }
    hc.workspace = ws;
    hc.workspace_bytes = ws_size;
    st = cph_harness_init(&a->harness, &hc);

    cph_stt_cfg_defaults(&sc);
    sc.api_key = k_key_placeholder;
    if (st == CPH_OK) {
        st = cph_stt_init(&a->stt, &cph_stt_deepgram, &sc, hc.transport, hc.clock, 7000);
    }
    cph_tts_cfg_defaults(&ttc);
    ttc.api_key = k_key_placeholder;
    ttc.voice_id = "VOICE_ID_FROM_ELEVENLABS";
    if (st == CPH_OK) {
        st = cph_tts_init(&a->tts, &cph_tts_elevenlabs, &ttc, cph_esp_transport_iface(&a->tts_transport), hc.clock,
                          20000);
    }
    cph_stt_stream_cfg_defaults(&a->live_cfg);
    a->live_cfg.api_key = k_key_placeholder;
    ESP_LOGI(TAG,
             "init: %s; workspace %u B, harness %u B, stt %u B, tts %u B, live session %u B, turn result %u B, "
             "cJSON heap bound %u B",
             cph_status_name(st), (unsigned)ws_size, (unsigned)sizeof(a->harness), (unsigned)sizeof(a->stt),
             (unsigned)sizeof(a->tts), (unsigned)sizeof(a->live), (unsigned)sizeof(a->turn),
             (unsigned)cph_json_heap_bound(&hc));
    if (st == CPH_OK && s_network_ready) {
        cph_dialog_t d;
        cph_live_audio_t mic;
        cph_audio_sink_t spk;
        cph_dialog_init(&d);
        d.stt = &a->stt;
        d.llm = &a->harness;
        d.tts = &a->tts;
        d.clock = hc.clock;
        d.live_cfg = &a->live_cfg;
        d.live_stream = cph_esp_stream_iface(&a->stream);
        d.rng = cph_esp_rng();
        d.live = &a->live;
        d.stream_state = &a->stream_state;
        d.tts_ws_cfg = &a->tts_ws_cfg;          /* one TTS socket per reply, HTTP as the fallback */
        d.tts_ws_stream = cph_esp_stream_iface(&a->tts_stream);
        d.tts_ws = &a->tts_ws;
        d.tts_ws_preopen = true;                /* handshake while the user is still speaking */
        memset(&mic, 0, sizeof(mic));
        mic.read = mic_read;
        mic.keep = a->keep;
        mic.keep_cap = sizeof(a->keep);
        cph_audio_sink_init(&spk, speaker_write, NULL);
        /* the robot state comes from the motor board (S3) in firmware; NULL would mean "unknown" and
         * withhold every motion (review M3) */
        a->ctx = cph_context_default();
        a->ctx.battery_pct = 80;
        st = cph_dialog_turn_live_stream(&d, &mic, &a->ctx, &spk, &a->turn);
        ESP_LOGI(TAG, "turn: %s, path %s, stt %u ms, llm %u ms, tts ttfb %u ms, end->audio %u ms", cph_status_name(st),
                 cph_stt_path_name(a->turn.stt_path), (unsigned)a->turn.stt_ms, (unsigned)a->turn.llm_ms,
                 (unsigned)a->turn.tts_ttfb_ms, (unsigned)a->turn.end_to_first_audio_ms);
    }
    ESP_LOGI(TAG, "tts socket session %u B; ws tts config %s", (unsigned)sizeof(a->tts_ws),
             cph_status_name(cph_tts_ws_cfg_validate(&a->tts_ws_cfg)));
    ESP_LOGI(TAG, "turn task stack: %u of %u bytes never used", (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)CPH_TURN_TASK_STACK);
    cph_esp_transport_deinit(&a->transport);
    cph_esp_transport_deinit(&a->tts_transport);
    heap_caps_free(ws);
    heap_caps_free(a);
    vTaskDelete(NULL);
}

void app_main(void)
{
    if (xTaskCreate(turn_task, "cph_turn", CPH_TURN_TASK_STACK, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "cannot create the turn task (%u bytes of stack)", (unsigned)CPH_TURN_TASK_STACK);
    }
}
