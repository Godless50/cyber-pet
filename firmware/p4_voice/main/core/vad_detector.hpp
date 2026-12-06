#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cp::voice {

struct VadConfig {
    uint32_t sample_rate_hz = 16000u;
    uint32_t frame_ms = 20u;            // 320 samples @ 16 kHz
    int32_t rms_threshold = 750;        // speech onset RMS in int16 units
    int32_t release_threshold = 450;    // hysteresis release RMS
    uint32_t onset_frames = 3u;         // 60 ms consecutive speech to trigger
    uint32_t hangover_frames = 35u;     // 700 ms silence to end utterance
    uint32_t max_utterance_ms = 14000u; // stay inside 15 s keep buffer
};

enum class VadEvent : uint8_t {
    kNone = 0,
    kSpeechStart,
    kSpeechActive,
    kSpeechEnd
};

/*
 * Lightweight deterministic energy VAD with hysteresis and utterance cap.
 * Runs per 20 ms PCM16 mono frame; no allocations, suitable for host testing and ESP32-P4.
 */
class VadDetector {
public:
    explicit VadDetector(VadConfig cfg = {}) noexcept : cfg_(cfg) {}

    void reset() noexcept {
        in_speech_ = false;
        onset_count_ = 0u;
        silence_count_ = 0u;
        utterance_ms_ = 0u;
        last_rms_ = 0;
    }

    [[nodiscard]] bool in_speech() const noexcept { return in_speech_; }
    [[nodiscard]] int32_t last_rms() const noexcept { return last_rms_; }
    [[nodiscard]] uint32_t utterance_ms() const noexcept { return utterance_ms_; }

    /* Computes integer RMS of a PCM16 little-endian frame. */
    [[nodiscard]] static int32_t compute_rms(std::span<const int16_t> samples) noexcept {
        if (samples.empty()) {
            return 0;
        }
        uint64_t sum_sq = 0u;
        for (int16_t s : samples) {
            const int64_t v = static_cast<int64_t>(s);
            sum_sq += static_cast<uint64_t>(v * v);
        }
        const double mean = static_cast<double>(sum_sq) / static_cast<double>(samples.size());
        return static_cast<int32_t>(std::sqrt(mean));
    }

    /* Feeds one PCM16 frame and returns the transition or steady-state event. */
    [[nodiscard]] VadEvent process(std::span<const int16_t> samples) noexcept {
        last_rms_ = compute_rms(samples);
        if (!in_speech_) {
            if (last_rms_ >= cfg_.rms_threshold) {
                ++onset_count_;
                if (onset_count_ >= cfg_.onset_frames) {
                    in_speech_ = true;
                    silence_count_ = 0u;
                    utterance_ms_ = onset_count_ * cfg_.frame_ms;
                    return VadEvent::kSpeechStart;
                }
            } else {
                onset_count_ = 0u;
            }
            return VadEvent::kNone;
        }

        utterance_ms_ += cfg_.frame_ms;
        if (utterance_ms_ >= cfg_.max_utterance_ms) {
            in_speech_ = false;
            onset_count_ = 0u;
            silence_count_ = 0u;
            return VadEvent::kSpeechEnd;
        }

        if (last_rms_ < cfg_.release_threshold) {
            ++silence_count_;
            if (silence_count_ >= cfg_.hangover_frames) {
                in_speech_ = false;
                onset_count_ = 0u;
                silence_count_ = 0u;
                return VadEvent::kSpeechEnd;
            }
        } else {
            silence_count_ = 0u;
        }
        return VadEvent::kSpeechActive;
    }

    /* Forces speech start (e.g. push-to-talk button). */
    void force_start() noexcept {
        in_speech_ = true;
        onset_count_ = cfg_.onset_frames;
        silence_count_ = 0u;
        utterance_ms_ = 0u;
    }

private:
    VadConfig cfg_{};
    bool in_speech_ = false;
    uint32_t onset_count_ = 0u;
    uint32_t silence_count_ = 0u;
    uint32_t utterance_ms_ = 0u;
    int32_t last_rms_ = 0;
};

} // namespace cp::voice
