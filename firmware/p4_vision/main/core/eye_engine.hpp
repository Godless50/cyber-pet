#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "cph_contract.h"

namespace cp::vision {

/*
 * Procedural 320x170 RGB565 animated eyes renderer for ST7789 1.9" display (spec 7.2, ADR-009).
 * Renders both eyes directly into a caller-supplied RGB565 framebuffer (108,800 bytes) with zero
 * heap allocations, hitting 30+ FPS easily on ESP32-P4.
 */
class EyeEngine {
public:
    static constexpr int kWidth = 320;
    static constexpr int kHeight = 170;
    static constexpr std::size_t kFrameBytes = static_cast<std::size_t>(kWidth) * kHeight * 2u;

    struct State {
        cph_mood_t mood = CPH_MOOD_NEUTRAL;
        uint8_t r = 0x3Fu;
        uint8_t g = 0xD0u;
        uint8_t b = 0xFFu;
        float gaze_x = 0.0f;   // -1.0 (left) .. +1.0 (right)
        float gaze_y = 0.0f;   // -1.0 (up)   .. +1.0 (down)
        float blink = 0.0f;    // 0.0 (open)  .. 1.0 (closed)
        uint32_t tick_ms = 0u;
    };

    /* Converts 24-bit RGB to big-endian RGB565 (native byte order for SPI ST7789). */
    [[nodiscard]] static constexpr uint16_t rgb565_be(uint8_t r, uint8_t g, uint8_t b) noexcept {
        const uint16_t v = static_cast<uint16_t>(((r & 0xF8u) << 8u) |
                                                 ((g & 0xFCu) << 3u) |
                                                 (b >> 3u));
        return static_cast<uint16_t>((v >> 8u) | (v << 8u));
    }

    void update(uint32_t now_ms, cph_mood_t target_mood, uint8_t r, uint8_t g, uint8_t b,
                float target_gaze_x, float target_gaze_y) noexcept {
        state_.mood = target_mood;
        state_.r = r;
        state_.g = g;
        state_.b = b;
        state_.tick_ms = now_ms;

        // Smooth gaze interpolation.
        const float cx = std::clamp(target_gaze_x, -1.0f, 1.0f);
        const float cy = std::clamp(target_gaze_y, -1.0f, 1.0f);
        state_.gaze_x += (cx - state_.gaze_x) * 0.25f;
        state_.gaze_y += (cy - state_.gaze_y) * 0.25f;

        // Natural periodic blink every ~3.8 s (duration 160 ms), or half-closed when sleepy.
        const uint32_t phase = now_ms % 3800u;
        if (phase < 80u) {
            state_.blink = static_cast<float>(phase) / 80.0f;
        } else if (phase < 160u) {
            state_.blink = 1.0f - static_cast<float>(phase - 80u) / 80.0f;
        } else {
            state_.blink = 0.0f;
        }
        if (state_.mood == CPH_MOOD_SLEEPY && state_.blink < 0.55f) {
            state_.blink = 0.55f;
        }
    }

    /* Renders a complete 320x170 RGB565 frame into `fb` (must have >= kWidth * kHeight elements). */
    void render(std::span<uint16_t> fb) const noexcept {
        if (fb.size() < static_cast<std::size_t>(kWidth * kHeight)) {
            return;
        }
        const uint16_t bg = rgb565_be(4u, 6u, 12u);
        std::fill_n(fb.data(), kWidth * kHeight, bg);

        const uint16_t eye_col = rgb565_be(state_.r, state_.g, state_.b);
        const uint16_t pupil_col = rgb565_be(8u, 12u, 20u);
        const uint16_t glint_col = rgb565_be(255u, 255u, 255u);

        const int gx_px = static_cast<int>(state_.gaze_x * 16.0f);
        const int gy_px = static_cast<int>(state_.gaze_y * 10.0f);

        int eye_rx = 42;
        int eye_ry = 48;
        if (state_.mood == CPH_MOOD_EXCITED || state_.mood == CPH_MOOD_SCARED) {
            eye_rx = 46;
            eye_ry = 54;
        } else if (state_.mood == CPH_MOOD_GRUMPY) {
            eye_ry = 36;
        }

        const int open_ry = std::max(3, static_cast<int>(static_cast<float>(eye_ry) * (1.0f - state_.blink)));

        draw_single_eye(fb, 92, 85, eye_rx, open_ry, gx_px, gy_px, eye_col, pupil_col, glint_col, true);
        draw_single_eye(fb, 228, 85, eye_rx, open_ry, gx_px, gy_px, eye_col, pupil_col, glint_col, false);
    }

    [[nodiscard]] const State &state() const noexcept { return state_; }

private:
    void draw_single_eye(std::span<uint16_t> fb, int cx, int cy, int rx, int ry,
                         int gx, int gy, uint16_t eye_col, uint16_t pupil_col,
                         uint16_t glint_col, bool is_left) const noexcept {
        const int y0 = std::max(0, cy - ry);
        const int y1 = std::min(kHeight - 1, cy + ry);
        const int x0 = std::max(0, cx - rx);
        const int x1 = std::min(kWidth - 1, cx + rx);

        const int rx2 = rx * rx;
        const int ry2 = ry * ry;
        const int px = cx + gx;
        const int py = cy + gy;
        const int pr = std::max(4, std::min(rx, ry) / 3);
        const int pr2 = pr * pr;

        for (int y = y0; y <= y1; ++y) {
            const int dy = y - cy;
            const int dy2 = dy * dy;
            uint16_t *row = fb.data() + y * kWidth;

            for (int x = x0; x <= x1; ++x) {
                const int dx = x - cx;
                // Super-ellipse rounded-rect eye shape (x^2/rx^2 + y^2/ry^2 <= 1)
                if ((dx * dx * ry2 + dy2 * rx2) > (rx2 * ry2)) {
                    continue;
                }

                // Mood brow/cheek cutouts
                if (state_.mood == CPH_MOOD_GRUMPY) {
                    const int slant = is_left ? (dx / 2) : (-dx / 2);
                    if (dy < slant - 12) {
                        continue;
                    }
                } else if ((state_.mood == CPH_MOOD_HAPPY || state_.mood == CPH_MOOD_LOVE) && dy > ry / 2) {
                    // Smiling lower arc
                    if ((dx * dx) < (rx2 / 2) && dy > (ry * 2) / 3) {
                        continue;
                    }
                }

                const int pdx = x - px;
                const int pdy = y - py;
                if ((pdx * pdx + pdy * pdy) <= pr2) {
                    const int gdx = x - (px - pr / 3);
                    const int gdy = y - (py - pr / 3);
                    row[x] = (gdx * gdx + gdy * gdy <= 9) ? glint_col : pupil_col;
                } else {
                    row[x] = eye_col;
                }
            }
        }
    }

    State state_{};
};

} // namespace cp::vision
