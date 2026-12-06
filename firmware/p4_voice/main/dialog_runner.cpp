#include "dialog_runner.hpp"

#include <array>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "cph_dialog.h"
#include "cph_esp_stream.h"
#include "cph_esp_transport.h"
#include "cph_harness.h"

namespace cp::voice {

namespace {
constexpr const char *kTag = "cp_dialog";

void *psram_alloc(std::size_t n) noexcept {
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p != nullptr ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}
} // namespace

struct DialogRunner::State {
    std::array<cph_provider_t, 2> providers{};
    cph_harness_t harness{};
    cph_esp_transport_t transport{};     // LLM + STT REST
    cph_esp_transport_t tts_transport{}; // TTS HTTP (second socket during LLM SSE)
    cph_esp_stream_t stt_stream{};       // Deepgram live WebSocket
    cph_esp_stream_t tts_stream{};       // ElevenLabs stream-input WebSocket
    cph_stt_t stt{};
    cph_tts_t tts{};
    cph_stt_stream_t live{};
    cph_stt_stream_cfg_t live_cfg{};
    cph_tts_ws_t tts_ws{};
    cph_tts_ws_cfg_t tts_ws_cfg{};
    cph_stream_state_t stream_state{};
    cph_dialog_result_t turn{};
    cph_result_t text_res{};
    uint8_t keep[16000u * 2u * 15u]{};   // 15 s PCM16 in PSRAM for WS reconnect / REST fallback
};

DialogRunner::~DialogRunner() noexcept {
    if (state_ != nullptr) {
        cph_esp_transport_deinit(&state_->transport);
        cph_esp_transport_deinit(&state_->tts_transport);
        heap_caps_free(state_);
        state_ = nullptr;
    }
    if (workspace_ != nullptr) {
        heap_caps_free(workspace_);
        workspace_ = nullptr;
    }
}

esp_err_t DialogRunner::init(const VoiceSecrets &secrets, WifiManager &wifi, S3Link &s3, AudioHal *audio) noexcept {
    wifi_ = &wifi;
    s3_ = &s3;
    audio_ = audio;
    turn_deadline_ms_ = secrets.turn_deadline_ms;
    use_live_stt_ = secrets.live_stt_ws;
    use_tts_ws_ = secrets.tts_ws;

    state_ = static_cast<State *>(psram_alloc(sizeof(State)));
    if (state_ == nullptr) {
        ESP_LOGE(kTag, "Out of PSRAM for DialogRunner::State (%u B)", static_cast<unsigned>(sizeof(State)));
        return ESP_ERR_NO_MEM;
    }
    std::memset(state_, 0, sizeof(State));

    const std::size_t prov_count = build_llm_providers(secrets, state_->providers);
    if (prov_count == 0u) {
        ESP_LOGW(kTag, "No LLM API key configured; set DeepSeek key via `set-key deepseek <key>` and reboot");
        return ESP_ERR_INVALID_STATE;
    }

    cph_esp_transport_config_t tc{};
    cph_esp_transport_config_defaults(&tc);
    if (cph_esp_transport_init(&state_->transport, &tc) != ESP_OK ||
        cph_esp_transport_init(&state_->tts_transport, &tc) != ESP_OK) {
        ESP_LOGE(kTag, "cph_esp_transport_init failed");
        return ESP_FAIL;
    }
    cph_esp_stream_init(&state_->stt_stream);
    cph_esp_stream_init(&state_->tts_stream);

    cph_harness_config_t hc{};
    cph_harness_config_defaults(&hc);
    hc.persona = kCyberPetPersona;
    hc.providers = state_->providers.data();
    hc.provider_count = prov_count;
    hc.total_deadline_ms = secrets.total_deadline_ms;
    hc.transport = cph_esp_transport_iface(&state_->transport);
    hc.clock = cph_esp_clock();

    const std::size_t ws_size = cph_harness_workspace_size(&hc);
    workspace_ = psram_alloc(ws_size);
    if (workspace_ == nullptr) {
        ESP_LOGE(kTag, "Out of PSRAM for harness workspace (%u B)", static_cast<unsigned>(ws_size));
        return ESP_ERR_NO_MEM;
    }
    hc.workspace = workspace_;
    hc.workspace_bytes = ws_size;

    cph_status_t st = cph_harness_init(&state_->harness, &hc);
    if (st != CPH_OK) {
        ESP_LOGE(kTag, "cph_harness_init failed: %s", cph_status_name(st));
        return ESP_FAIL;
    }

    if (!secrets.deepgram_api_key.empty()) {
        cph_stt_cfg_t sc{};
        cph_stt_cfg_defaults(&sc);
        sc.api_key = secrets.deepgram_api_key.c_str();
        st = cph_stt_init(&state_->stt, &cph_stt_deepgram, &sc, hc.transport, hc.clock, 7000u);
        if (st == CPH_OK) {
            cph_stt_stream_cfg_defaults(&state_->live_cfg);
            state_->live_cfg.api_key = secrets.deepgram_api_key.c_str();
            has_stt_ = true;
        }
    }

    if (!secrets.elevenlabs_api_key.empty() && !secrets.elevenlabs_voice_id.empty()) {
        cph_tts_cfg_t ttc{};
        cph_tts_cfg_defaults(&ttc);
        ttc.api_key = secrets.elevenlabs_api_key.c_str();
        ttc.voice_id = secrets.elevenlabs_voice_id.c_str();
        st = cph_tts_init(&state_->tts, &cph_tts_elevenlabs, &ttc,
                          cph_esp_transport_iface(&state_->tts_transport), hc.clock, 20000u);
        if (st == CPH_OK) {
            cph_tts_ws_cfg_defaults(&state_->tts_ws_cfg);
            state_->tts_ws_cfg.api_key = secrets.elevenlabs_api_key.c_str();
            state_->tts_ws_cfg.voice_id = secrets.elevenlabs_voice_id.c_str();
            has_tts_ = true;
        }
    }

    ESP_LOGI(kTag, "Harness ready: primary=%s (%s), providers=%u, stt=%s, tts=%s, workspace=%u B",
             state_->providers[0].cfg.name, state_->providers[0].cfg.model,
             static_cast<unsigned>(prov_count),
             has_stt_ ? "Deepgram" : "OFF",
             has_tts_ ? "ElevenLabs" : "OFF",
             static_cast<unsigned>(ws_size));
    return ESP_OK;
}

esp_err_t DialogRunner::start_voice_loop() noexcept {
    if (state_ == nullptr || audio_ == nullptr || !has_stt_ || !has_tts_) {
        ESP_LOGW(kTag, "Voice loop inactive (requires AudioHal + Deepgram + ElevenLabs keys); USB `ask` is ready");
        return ESP_OK;
    }
    if (xTaskCreate(&DialogRunner::voice_task, "cp_turn", kTurnTaskStackBytes, this, 5, &task_) != pdPASS) {
        ESP_LOGE(kTag, "Failed to create cp_turn task (%u B stack)", static_cast<unsigned>(kTurnTaskStackBytes));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void DialogRunner::ask_text(std::string_view user_text) noexcept {
    if (state_ == nullptr) {
        ESP_LOGW(kTag, "Harness not initialized");
        return;
    }
    if (!wifi_->is_connected()) {
        ESP_LOGW(kTag, "Wi-Fi offline; cannot call DeepSeek");
        if (audio_ != nullptr) {
            audio_->play_local_sfx(CPH_SFX_BEEP_SAD);
        }
        return;
    }

    int8_t hour = -1;
    int8_t minute = 0;
    wifi_->get_local_time(hour, minute);
    const cph_context_t ctx = s3_->snapshot_context(hour, minute);

    // Immediate local acknowledgement (ADR-020).
    s3_->send_mood(CPH_MOOD_CURIOUS, 0x3Fu, 0xD0u, 0xFFu);
    if (audio_ != nullptr) {
        audio_->play_local_sfx(CPH_SFX_HMM);
    }

    char buf[CPH_USER_TEXT_MAX_BYTES + 1u]{};
    const std::size_t n = user_text.size() < CPH_USER_TEXT_MAX_BYTES ? user_text.size() : CPH_USER_TEXT_MAX_BYTES;
    std::memcpy(buf, user_text.data(), n);
    buf[n] = '\0';

    const cph_status_t st = cph_harness_ask(&state_->harness, buf, &ctx, &state_->text_res);
    if (st != CPH_OK) {
        ESP_LOGE(kTag, "cph_harness_ask error: %s", cph_status_name(st));
        return;
    }

    if (state_->text_res.source == CPH_SRC_LLM) {
        ESP_LOGI(kTag, "[LLM %u ms | mood=%s | steps=%u] %s",
                 static_cast<unsigned>(state_->text_res.total_latency_ms),
                 cph_mood_name(state_->text_res.reply.mood),
                 static_cast<unsigned>(state_->text_res.reply.plan_len),
                 state_->text_res.reply.speech);
        dispatch_reply(state_->text_res.reply);
    } else {
        ESP_LOGW(kTag, "[CANNED id=%d | %u ms] mood=%s",
                 static_cast<int>(state_->text_res.canned),
                 static_cast<unsigned>(state_->text_res.total_latency_ms),
                 cph_mood_name(state_->text_res.reply.mood));
        dispatch_reply(state_->text_res.reply);
    }
}

void DialogRunner::dispatch_reply(const cph_reply_t &reply) noexcept {
    // Reaction order (spec 3.3): eyes -> sound -> wheels.
    s3_->send_mood(reply.mood, reply.eye_r, reply.eye_g, reply.eye_b);
    if (audio_ != nullptr && reply.sfx != CPH_SFX_NONE) {
        audio_->play_local_sfx(reply.sfx);
    }
    for (uint8_t i = 0u; i < reply.plan_len; ++i) {
        s3_->send_gesture(reply.plan[i]);
    }
}

std::size_t DialogRunner::mic_read_trampoline(void *user, uint8_t *buf, std::size_t cap,
                                              uint32_t timeout_ms, bool *eos) noexcept {
    auto *audio = static_cast<AudioHal *>(user);
    return audio->read_mic_utterance(buf, cap, timeout_ms, eos);
}

void DialogRunner::voice_task(void *arg) noexcept {
    static_cast<DialogRunner *>(arg)->run_voice_loop();
}

void DialogRunner::run_voice_loop() noexcept {
    ESP_LOGI(kTag, "Voice turn loop active (stack=%u B)", static_cast<unsigned>(kTurnTaskStackBytes));
    for (;;) {
        audio_->wait_for_speech_start();

        // Instant local reaction before cloud round-trip (ADR-020).
        s3_->send_mood(CPH_MOOD_CURIOUS, 0x3Fu, 0xD0u, 0xFFu);
        audio_->play_local_sfx(CPH_SFX_BEEP_HAPPY);

        if (!wifi_->is_connected()) {
            ESP_LOGW(kTag, "Offline pet mode: skipping cloud turn");
            s3_->send_mood(CPH_MOOD_SAD, 0x40u, 0x60u, 0xFFu);
            audio_->play_local_sfx(CPH_SFX_BEEP_SAD);
            continue;
        }

        int8_t hour = -1;
        int8_t minute = 0;
        wifi_->get_local_time(hour, minute);
        const cph_context_t ctx = s3_->snapshot_context(hour, minute);

        cph_dialog_t dlg{};
        cph_dialog_init(&dlg);
        dlg.stt = &state_->stt;
        dlg.llm = &state_->harness;
        dlg.tts = &state_->tts;
        dlg.clock = cph_esp_clock();
        dlg.turn_deadline_ms = turn_deadline_ms_;
        dlg.stream_state = &state_->stream_state;

        if (use_live_stt_) {
            dlg.live_cfg = &state_->live_cfg;
            dlg.live_stream = cph_esp_stream_iface(&state_->stt_stream);
            dlg.rng = cph_esp_rng();
            dlg.live = &state_->live;
        }
        if (use_tts_ws_) {
            dlg.tts_ws_cfg = &state_->tts_ws_cfg;
            dlg.tts_ws_stream = cph_esp_stream_iface(&state_->tts_stream);
            dlg.tts_ws = &state_->tts_ws;
            dlg.tts_ws_preopen = true;
        }

        cph_live_audio_t mic{};
        cph_live_audio_init(&mic, &DialogRunner::mic_read_trampoline, audio_);
        mic.keep = state_->keep;
        mic.keep_cap = sizeof(state_->keep);

        cph_audio_sink_t spk = audio_->speaker_sink();
        const cph_status_t st = cph_dialog_turn_live_stream(&dlg, &mic, &ctx, &spk, &state_->turn);

        ESP_LOGI(kTag, "Turn done (%s): stt=%u ms, llm=%u ms, tts_ttfb=%u ms, end->audio=%u ms, stack_hwm=%u B",
                 cph_status_name(st),
                 static_cast<unsigned>(state_->turn.stt_ms),
                 static_cast<unsigned>(state_->turn.llm_ms),
                 static_cast<unsigned>(state_->turn.tts_ttfb_ms),
                 static_cast<unsigned>(state_->turn.end_to_first_audio_ms),
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

        if (st == CPH_OK) {
            dispatch_reply(state_->turn.llm.reply);
        }
    }
}

} // namespace cp::voice
