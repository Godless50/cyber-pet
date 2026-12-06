#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <vector>

#include "core/eye_engine.hpp"
#include "core/vision_coordinator.hpp"

namespace {

using Clock = std::chrono::steady_clock;

void test_eye_engine_and_coordinator() {
    cp::vision::EyeEngine eyes{};
    std::vector<uint16_t> fb(cp::vision::EyeEngine::kWidth * cp::vision::EyeEngine::kHeight, 0u);

    // Verify all 10 moods render non-blank frames without out-of-bounds.
    for (int m = 0; m < CPH_MOOD_COUNT; ++m) {
        const auto mood = static_cast<cph_mood_t>(m);
        const cph_mood_info_t *info = cph_mood_info(mood);
        assert(info != nullptr);
        eyes.update(1000u + static_cast<uint32_t>(m) * 50u, mood, info->r, info->g, info->b, 0.4f, -0.2f);
        eyes.render(fb);

        const uint16_t bg = cp::vision::EyeEngine::rgb565_be(4u, 6u, 12u);
        std::size_t non_bg = 0u;
        for (uint16_t px : fb) {
            if (px != bg) {
                ++non_bg;
            }
        }
        assert(non_bg > 2000u);
    }

    // Verify CP_MSG_FACE encode -> cp_parser_feed -> CP_MSG_MOOD decode round-trip.
    cp::vision::VisionCoordinator coord{};
    coord.reset();
    cp::vision::FaceDetection face{};
    face.valid = true;
    face.azimuth_deg = -25;
    face.elevation_deg = 10;
    face.maturity_pct = 35u;
    face.child_present = true;
    face.person_id = 42u;
    coord.update_tracking(face);
    assert(coord.servo_angle_deg() < 0.0f);
    assert(coord.gaze_x() < 0.0f && coord.gaze_y() > 0.0f);

    std::array<uint8_t, CP_MAX_FRAME> wire{};
    const std::size_t flen = coord.encode_face(1u, face, wire);
    assert(flen > 0u);

    cp_parser_t parser{};
    cp_parser_init(&parser);
    cp_frame_t frame{};
    std::size_t consumed = 0u;
    assert(cp_parser_feed(&parser, wire.data(), flen, &consumed, &frame));
    assert(frame.type == CP_MSG_FACE && frame.len == 6u);
    assert(frame.payload[0] == 1u && frame.payload[1] == 1u);
    assert(static_cast<int8_t>(frame.payload[2]) == -25);
    assert(frame.payload[3] == 35u);
    assert(frame.payload[4] == 42u && frame.payload[5] == 0u);

    const std::array<uint8_t, 4> mood_pl{static_cast<uint8_t>(CPH_MOOD_GRUMPY), 0xFFu, 0x40u, 0x20u};
    coord.on_mood_payload(mood_pl);
    assert(coord.mood() == CPH_MOOD_GRUMPY && coord.eye_r() == 0xFFu);
}

void bench_eye_engine() {
    cp::vision::EyeEngine eyes{};
    std::vector<uint16_t> fb(cp::vision::EyeEngine::kWidth * cp::vision::EyeEngine::kHeight, 0u);

    constexpr int kIters = 500;
    std::vector<double> us(kIters);
    for (int i = 0; i < kIters; ++i) {
        const auto t0 = Clock::now();
        eyes.update(static_cast<uint32_t>(i * 33), CPH_MOOD_HAPPY, 0xFFu, 0xD0u, 0x30u, 0.3f, 0.1f);
        eyes.render(fb);
        const auto t1 = Clock::now();
        us[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
    std::sort(us.begin(), us.end());
    const double p50 = us[kIters / 2];
    const double p95 = us[(kIters * 95) / 100];
    const double max = us.back();

    std::printf("\n=== P4 #1 Vision (Stage 4) Resource & Latency Benchmark ===\n");
    std::printf("  EyeEngine state:      %zu B\n", sizeof(cp::vision::EyeEngine));
    std::printf("  VisionCoordinator:    %zu B\n", sizeof(cp::vision::VisionCoordinator));
    std::printf("  RGB565 framebuffer:   %zu B (%.1f KB, 320x170x2)\n",
                cp::vision::EyeEngine::kFrameBytes,
                static_cast<double>(cp::vision::EyeEngine::kFrameBytes) / 1024.0);
    std::printf("  Eye render (host O2): p50=%.1f us, p95=%.1f us, max=%.1f us (host ceiling ~%.0f FPS)\n",
                p50, p95, max, 1e6 / p50);
}

} // namespace

int main() {
    test_eye_engine_and_coordinator();
    std::printf("ALL p4_vision C++20 core tests PASSED\n");
    bench_eye_engine();
    return 0;
}
