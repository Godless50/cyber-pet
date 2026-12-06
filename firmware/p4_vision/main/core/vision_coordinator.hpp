#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "cp_proto.h"
#include "cph_contract.h"

namespace cp::vision {

struct FaceDetection {
    bool valid = false;
    int8_t azimuth_deg = 0;       // -60..+60 deg
    int8_t elevation_deg = 0;     // -45..+45 deg
    uint8_t maturity_pct = 0u;    // 0..100 (0 = child/unknown)
    bool child_present = false;
    uint16_t person_id = 0u;      // 0 = unknown
};

/*
 * Coordinates P4 #1 Vision state: smooths camera pan servo angle, eye gaze target,
 * and encodes CP_MSG_FACE (0x21) for P4 #2 while decoding incoming CP_MSG_MOOD (0x20).
 */
class VisionCoordinator {
public:
    static constexpr uint8_t kFaceFlagChildNearby = 1u << 0;

    void reset() noexcept {
        mood_ = CPH_MOOD_NEUTRAL;
        eye_r_ = 0x3Fu;
        eye_g_ = 0xD0u;
        eye_b_ = 0xFFu;
        servo_angle_deg_ = 0.0f;
        gaze_x_ = 0.0f;
        gaze_y_ = 0.0f;
        tx_seq_ = 0u;
    }

    void on_mood_payload(std::span<const uint8_t> payload) noexcept {
        if (payload.size() < 4u) {
            return;
        }
        const uint8_t m = payload[0];
        mood_ = (m < CPH_MOOD_COUNT) ? static_cast<cph_mood_t>(m) : CPH_MOOD_NEUTRAL;
        eye_r_ = payload[1];
        eye_g_ = payload[2];
        eye_b_ = payload[3];
    }

    void update_tracking(const FaceDetection &face) noexcept {
        if (!face.valid) {
            // Gently return gaze toward center when nobody is in frame.
            gaze_x_ *= 0.90f;
            gaze_y_ *= 0.90f;
            return;
        }
        gaze_x_ = std::clamp(static_cast<float>(face.azimuth_deg) / 45.0f, -1.0f, 1.0f);
        gaze_y_ = std::clamp(static_cast<float>(face.elevation_deg) / 35.0f, -1.0f, 1.0f);

        // Proportional pan servo tracking with deadband (prevents SG90 jitter).
        if (face.azimuth_deg > 5 || face.azimuth_deg < -5) {
            servo_angle_deg_ = std::clamp(servo_angle_deg_ + static_cast<float>(face.azimuth_deg) * 0.15f,
                                          -60.0f, 60.0f);
        }
    }

    [[nodiscard]] std::size_t encode_face(uint8_t face_count, const FaceDetection &primary,
                                          std::span<uint8_t> out) noexcept {
        const uint8_t flags = primary.child_present ? kFaceFlagChildNearby : 0u;
        const std::array<uint8_t, 6> payload{
            face_count,
            flags,
            static_cast<uint8_t>(primary.azimuth_deg),
            primary.maturity_pct > 100u ? uint8_t{100u} : primary.maturity_pct,
            static_cast<uint8_t>(primary.person_id & 0xFFu),
            static_cast<uint8_t>((primary.person_id >> 8u) & 0xFFu)
        };
        return cp_frame_encode(CP_MSG_FACE, tx_seq_++, payload.data(), payload.size(), out.data(), out.size());
    }

    [[nodiscard]] cph_mood_t mood() const noexcept { return mood_; }
    [[nodiscard]] uint8_t eye_r() const noexcept { return eye_r_; }
    [[nodiscard]] uint8_t eye_g() const noexcept { return eye_g_; }
    [[nodiscard]] uint8_t eye_b() const noexcept { return eye_b_; }
    [[nodiscard]] float servo_angle_deg() const noexcept { return servo_angle_deg_; }
    [[nodiscard]] float gaze_x() const noexcept { return gaze_x_; }
    [[nodiscard]] float gaze_y() const noexcept { return gaze_y_; }

private:
    cph_mood_t mood_ = CPH_MOOD_NEUTRAL;
    uint8_t eye_r_ = 0x3Fu;
    uint8_t eye_g_ = 0xD0u;
    uint8_t eye_b_ = 0xFFu;
    float servo_angle_deg_ = 0.0f;
    float gaze_x_ = 0.0f;
    float gaze_y_ = 0.0f;
    uint8_t tx_seq_ = 0u;
};

} // namespace cp::vision
