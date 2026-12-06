#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "cph_contract.h"

namespace cp::voice {

/*
 * Procedural 16 kHz mono PCM16 synthesizer for instant (<10 ms) local robot sound effects
 * (ADR-020: immediate local reaction before cloud STT/LLM/TTS arrives, and offline fallback).
 * Zero allocations; writes directly into caller buffer.
 */
class SfxSynth {
public:
    static constexpr uint32_t kSampleRateHz = 16000u;
    static constexpr float kTwoPi = 6.28318530717958647692f;

    /*
     * Renders a short expressive tone sweep for `sfx` into `out_samples`.
     * Returns the number of PCM16 samples written (0 for CPH_SFX_NONE).
     */
    [[nodiscard]] static std::size_t render(cph_sfx_t sfx, std::span<int16_t> out_samples,
                                            float gain = 0.25f) noexcept {
        if (sfx == CPH_SFX_NONE || out_samples.empty()) {
            return 0u;
        }

        struct ToneSpec {
            float f_start_hz;
            float f_end_hz;
            uint32_t duration_ms;
            float tremolo_hz;
        };

        ToneSpec spec{440.0f, 660.0f, 160u, 0.0f};
        switch (sfx) {
            case CPH_SFX_GASP:       spec = {380.0f, 920.0f, 140u, 0.0f}; break;
            case CPH_SFX_GIGGLE:     spec = {520.0f, 880.0f, 220u, 18.0f}; break;
            case CPH_SFX_HMM:        spec = {260.0f, 340.0f, 200u, 0.0f}; break;
            case CPH_SFX_YAWN:       spec = {420.0f, 190.0f, 360u, 0.0f}; break;
            case CPH_SFX_PURR:       spec = {120.0f, 130.0f, 320u, 24.0f}; break;
            case CPH_SFX_BEEP_HAPPY: spec = {660.0f, 1046.0f, 150u, 0.0f}; break;
            case CPH_SFX_BEEP_SAD:   spec = {520.0f, 280.0f, 240u, 0.0f}; break;
            case CPH_SFX_GROWL:      spec = {160.0f, 110.0f, 260u, 32.0f}; break;
            case CPH_SFX_WHEE:       spec = {440.0f, 1320.0f, 260u, 10.0f}; break;
            default:                 return 0u;
        }

        std::size_t total = (static_cast<std::size_t>(kSampleRateHz) * spec.duration_ms) / 1000u;
        if (total > out_samples.size()) {
            total = out_samples.size();
        }
        if (total == 0u) {
            return 0u;
        }

        const float clamped_gain = (gain < 0.0f) ? 0.0f : (gain > 0.9f ? 0.9f : gain);
        const float inv_n = 1.0f / static_cast<float>(total);
        float phase = 0.0f;

        for (std::size_t i = 0u; i < total; ++i) {
            const float t_norm = static_cast<float>(i) * inv_n;
            const float freq = spec.f_start_hz + (spec.f_end_hz - spec.f_start_hz) * t_norm;
            phase += (kTwoPi * freq) / static_cast<float>(kSampleRateHz);
            if (phase >= kTwoPi) {
                phase -= kTwoPi;
            }

            // Smooth raised-cosine fade in/out (15% edges) to prevent speaker clicks.
            float env = 1.0f;
            if (t_norm < 0.15f) {
                env = t_norm / 0.15f;
            } else if (t_norm > 0.85f) {
                env = (1.0f - t_norm) / 0.15f;
            }
            if (spec.tremolo_hz > 0.0f) {
                const float t_sec = static_cast<float>(i) / static_cast<float>(kSampleRateHz);
                env *= 0.65f + 0.35f * std::sin(kTwoPi * spec.tremolo_hz * t_sec);
            }

            const float sample = std::sin(phase) * env * clamped_gain * 32767.0f;
            out_samples[i] = static_cast<int16_t>(sample);
        }
        return total;
    }
};

} // namespace cp::voice
