#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace cp::motion {

struct SensorSnapshot {
    uint16_t front_min_mm = 2000u; // VL53L5CX + forward lidar sectors
    uint16_t rear_min_mm = 2000u;  // rear lidar sectors
    uint8_t cliff_mask = 0u;       // bit 0..3 = cliff detected by downward sensors
    bool imu_lifted = false;       // MPU6050: robot picked up
    bool imu_bumped = false;       // MPU6050: sudden impact
    int16_t speed_mm_s = 0;        // wheel encoder speed
    std::array<uint8_t, 16> lidar_sectors_cm{}; // 16x 22.5-deg sectors (255 = clear / >=255 cm)
};

enum class ReflexReason : uint8_t {
    kNone = 0,
    kFrontObstacle,
    kRearObstacle,
    kCliff,
    kLifted
};

/*
 * Deterministic Stage 2 safety reflex engine (runs on ESP32-S3 at 200 Hz).
 * Lower-level reflexes ALWAYS override upper-level P4 commands & gestures (ADR-001 / spec 3.1).
 * Also computes the continuous proximity speed scale K_dyn in [0.20 .. 1.00].
 */
class ReflexEngine {
public:
    static constexpr uint16_t kFrontStopMm = 150u;
    static constexpr uint16_t kRearStopMm = 150u;
    static constexpr uint16_t kSlowdownEndMm = 1000u;

    /*
     * Continuous safety curve K_dyn in [0.20 .. 1.00]:
     *   <= 150 mm  -> 0.20 (plus forward motion blocked)
     *   >= 1000 mm -> 1.00
     */
    [[nodiscard]] static float compute_k_dyn(uint16_t min_dist_mm) noexcept {
        if (min_dist_mm <= kFrontStopMm) {
            return 0.20f;
        }
        if (min_dist_mm >= kSlowdownEndMm) {
            return 1.00f;
        }
        const float t = static_cast<float>(min_dist_mm - kFrontStopMm) /
                        static_cast<float>(kSlowdownEndMm - kFrontStopMm);
        return 0.20f + 0.80f * t;
    }

    /*
     * Filters requested (throttle_permille, steer_permille) against current sensors.
     * Sets `reason` to the highest-priority active reflex that modified/blocked the command.
     */
    void filter_command(const SensorSnapshot &s, int16_t &throttle_permille,
                        int16_t &steer_permille, ReflexReason &reason) const noexcept {
        reason = ReflexReason::kNone;

        // 1. Cliff detected: immediate neutral + forbid all wheel throttle.
        if (s.cliff_mask != 0u) {
            throttle_permille = 0;
            reason = ReflexReason::kCliff;
            return;
        }

        // 2. Lifted in air: forbid wheel throttle (steering still allowed for air_panic_wiggle / steer_look).
        if (s.imu_lifted) {
            if (throttle_permille != 0) {
                throttle_permille = 0;
                reason = ReflexReason::kLifted;
            }
            return;
        }

        // 3. Directional obstacle stop (allows backing away from front obstacle and vice-versa).
        if (throttle_permille > 0 && s.front_min_mm < kFrontStopMm) {
            throttle_permille = 0;
            reason = ReflexReason::kFrontObstacle;
            return;
        }
        if (throttle_permille < 0 && s.rear_min_mm < kRearStopMm) {
            throttle_permille = 0;
            reason = ReflexReason::kRearObstacle;
            return;
        }

        // 4. Smooth continuous proximity scaling K_dyn.
        const uint16_t dir_dist = (throttle_permille >= 0) ? s.front_min_mm : s.rear_min_mm;
        const float k = compute_k_dyn(dir_dist);
        throttle_permille = static_cast<int16_t>(static_cast<float>(throttle_permille) * k);
        (void)steer_permille;
    }
};

} // namespace cp::motion
