#pragma once

#include <cstdint>
#include <string_view>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "audio_hal.hpp"
#include "core/voice_config.hpp"
#include "s3_link.hpp"
#include "wifi_manager.hpp"

namespace cp::voice {

/*
 * Owns the 24 KB-stack FreeRTOS dialogue task and PSRAM-allocated AI harness state
 * (DeepSeek deepseek-flash primary LLM + Deepgram STT + ElevenLabs TTS).
 * Supports both full voice turns and direct text queries (`ask_text`) from USB console.
 */
class DialogRunner {
public:
    static constexpr uint32_t kTurnTaskStackBytes = 24u * 1024u;

    DialogRunner() = default;
    ~DialogRunner() noexcept;

    DialogRunner(const DialogRunner &) = delete;
    DialogRunner &operator=(const DialogRunner &) = delete;

    esp_err_t init(const VoiceSecrets &secrets, WifiManager &wifi, S3Link &s3, AudioHal *audio) noexcept;
    esp_err_t start_voice_loop() noexcept;

    /* Runs a single text-only LLM turn (useful for desk testing DeepSeek without mic/STT/TTS). */
    void ask_text(std::string_view user_text) noexcept;

private:
    struct State;

    static void voice_task(void *arg) noexcept;
    static std::size_t mic_read_trampoline(void *user, uint8_t *buf, std::size_t cap,
                                           uint32_t timeout_ms, bool *eos) noexcept;

    void run_voice_loop() noexcept;
    void dispatch_reply(const cph_reply_t &reply) noexcept;

    State *state_ = nullptr;
    void *workspace_ = nullptr;
    WifiManager *wifi_ = nullptr;
    S3Link *s3_ = nullptr;
    AudioHal *audio_ = nullptr;
    TaskHandle_t task_ = nullptr;
    bool has_stt_ = false;
    bool has_tts_ = false;
    bool use_live_stt_ = false;
    bool use_tts_ws_ = false;
    uint32_t turn_deadline_ms_ = 30000u;
};

} // namespace cp::voice
