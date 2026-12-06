#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cph_audio.h"
#include "cph_contract.h"
#include "core/pcm_ring_buffer.hpp"
#include "core/vad_detector.hpp"

namespace cp::voice {

struct AudioPins {
    int i2c_sda = 7;
    int i2c_scl = 8;
    int i2s_mclk = 13;
    int i2s_bclk = 12;
    int i2s_lrck = 10;
    int i2s_dout = 9;
    int i2s_din = 11;
    int pa_ctrl = 53;
};

/*
 * Full-duplex 16 kHz mono PCM16 audio subsystem for JC-ESP32P4-M3-DEV:
 *   - ES8311 codec (I2C 0x18 + I2S0) + NS4150 speaker amp (PA_CTRL GPIO53).
 *   - Speaker playback task backed by a 64 KB PSRAM ring buffer (2 s @ 16 kHz PCM16)
 *     implementing cph_audio_sink_t (write / space / wait) with true TCP/WS backpressure.
 *   - Microphone capture task feeding VadDetector and a 96 KB PSRAM capture ring (3 s)
 *     so speech onset is never lost during Deepgram WebSocket TLS handshake.
 */
class AudioHal {
public:
    static constexpr uint32_t kSampleRateHz = 16000u;
    static constexpr std::size_t kSpeakerRingBytes = 64u * 1024u; // 2.0 s @ 32 KB/s
    static constexpr std::size_t kMicRingBytes = 96u * 1024u;     // 3.0 s @ 32 KB/s

    AudioHal() = default;
    ~AudioHal() noexcept;

    AudioHal(const AudioHal &) = delete;
    AudioHal &operator=(const AudioHal &) = delete;

    esp_err_t init(const AudioPins &pins, int32_t vad_rms_threshold) noexcept;

    /* Returns a cph_audio_sink_t bound to this speaker ring with space() and wait() backpressure. */
    [[nodiscard]] cph_audio_sink_t speaker_sink() noexcept;

    /* Plays a short procedural local SFX immediately (<10 ms) for instant robot reaction (ADR-020). */
    void play_local_sfx(cph_sfx_t sfx) noexcept;

    /* Blocks until VAD detects speech start (or force_utterance_start() is called). */
    void wait_for_speech_start() noexcept;

    /* Forces a new utterance capture (e.g. push-to-talk button). */
    void force_utterance_start() noexcept;

    /*
     * cph_live_audio_t::read callback compatible method: drains captured PCM16 from mic ring
     * until `timeout_ms` elapses or VAD signals end-of-utterance (*eos = true).
     */
    std::size_t read_mic_utterance(uint8_t *buf, std::size_t cap, uint32_t timeout_ms, bool *eos) noexcept;

    /* Sets PA amplifier mute/unmute (NS4150 PA_CTRL). */
    void set_speaker_enabled(bool on) noexcept;

private:
    static void speaker_task(void *arg) noexcept;
    static void mic_task(void *arg) noexcept;

    static bool sink_write_cb(void *user, const uint8_t *pcm, std::size_t len) noexcept;
    static std::size_t sink_space_cb(void *user) noexcept;
    static bool sink_wait_cb(void *user, uint32_t timeout_ms) noexcept;

    void run_speaker_loop() noexcept;
    void run_mic_loop() noexcept;

    AudioPins pins_{};
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    i2s_chan_handle_t tx_chan_ = nullptr;
    i2s_chan_handle_t rx_chan_ = nullptr;
    esp_codec_dev_handle_t codec_ = nullptr;

    uint8_t *spk_storage_ = nullptr;
    uint8_t *mic_storage_ = nullptr;
    PcmRingBuffer spk_ring_{};
    PcmRingBuffer mic_ring_{};

    SemaphoreHandle_t spk_mutex_ = nullptr;
    SemaphoreHandle_t spk_space_sem_ = nullptr;
    SemaphoreHandle_t spk_data_sem_ = nullptr;

    SemaphoreHandle_t mic_mutex_ = nullptr;
    SemaphoreHandle_t mic_data_sem_ = nullptr;
    SemaphoreHandle_t speech_start_sem_ = nullptr;

    VadDetector vad_{};
    std::atomic<bool> utterance_active_{false};
    std::atomic<bool> utterance_eos_{false};
    std::atomic<bool> running_{false};

    TaskHandle_t spk_task_ = nullptr;
    TaskHandle_t mic_task_ = nullptr;
};

} // namespace cp::voice
