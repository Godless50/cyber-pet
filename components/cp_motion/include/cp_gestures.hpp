#pragma once

#include <cstdint>

#include "cp_proto.h"

namespace cp::motion {

struct MotionSetpoint {
    int16_t throttle_permille = 0; // -1000..+1000
    int16_t steer_permille = 0;    // -1000..+1000
    bool active = false;
};

/*
 * Procedural 200 Hz generator for all 7 CyberPet body gestures (spec 9.5, Stage 2):
 *   1. CP_GESTURE_STEER_LOOK       - turns front wheels toward speaker (-100..+100 -> -1000..+1000)
 *   2. CP_GESTURE_PET_WIGGLE       - playful steering tail-wag (1..4 cycles)
 *   3. CP_GESTURE_SUSPENSION_NOD   - short forward pulse + brake to compress springs (1..3 nods)
 *   4. CP_GESTURE_SLY_CREEP        - slow cautious forward creep (5..30% throttle)
 *   5. CP_GESTURE_STARTLED_BACK    - quick hop backward (10..40% reverse throttle)
 *   6. CP_GESTURE_AIR_PANIC_WIGGLE - wheel/steering wiggle when lifted off the floor
 *   7. CP_GESTURE_GRUMPY_SHIMMY    - irritated steering + micro-rocking shimmy
 */
class GesturePlayer {
public:
    void reset() noexcept {
        active_ = false;
        gesture_ = {};
        start_ms_ = 0u;
    }

    /* Starts a gesture; clamps param & duration_ms to spec bounds. Returns false if unknown id. */
    [[nodiscard]] bool start(const cp_gesture_t &g, uint32_t now_ms) noexcept;

    void cancel() noexcept { active_ = false; }

    [[nodiscard]] bool is_active() const noexcept { return active_; }
    [[nodiscard]] uint8_t active_id() const noexcept { return active_ ? gesture_.gesture_id : 0u; }

    /* Evaluates current (throttle, steer) setpoint at `now_ms`. Auto-stops on duration expiry. */
    [[nodiscard]] MotionSetpoint step(uint32_t now_ms) noexcept;

private:
    bool active_ = false;
    cp_gesture_t gesture_{};
    uint32_t start_ms_ = 0u;
};

} // namespace cp::motion
