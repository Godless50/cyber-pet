#include "cp_gestures.hpp"

#include <algorithm>
#include <cmath>

namespace cp::motion {

namespace {
constexpr float kTwoPi = 6.28318530717958647692f;
} // namespace

bool GesturePlayer::start(const cp_gesture_t &g, uint32_t now_ms) noexcept {
    if (g.gesture_id < CP_GESTURE_STEER_LOOK || g.gesture_id > CP_GESTURE_GRUMPY_SHIMMY) {
        return false;
    }
    gesture_ = g;
    if (gesture_.duration_ms == 0u) {
        gesture_.duration_ms = 400u;
    } else if (gesture_.duration_ms > CP_MOTION_MAX_DURATION_MS) {
        gesture_.duration_ms = CP_MOTION_MAX_DURATION_MS;
    }
    start_ms_ = now_ms;
    active_ = true;
    return true;
}

MotionSetpoint GesturePlayer::step(uint32_t now_ms) noexcept {
    if (!active_) {
        return {};
    }
    const uint32_t elapsed = now_ms - start_ms_;
    if (elapsed >= gesture_.duration_ms) {
        active_ = false;
        return {};
    }

    const float t = static_cast<float>(elapsed) / static_cast<float>(gesture_.duration_ms);
    MotionSetpoint sp{};
    sp.active = true;

    switch (gesture_.gesture_id) {
        case CP_GESTURE_STEER_LOOK: {
            const int16_t p = std::clamp<int16_t>(gesture_.param, -100, 100);
            sp.steer_permille = static_cast<int16_t>(p * 10);
            sp.throttle_permille = 0;
            break;
        }
        case CP_GESTURE_PET_WIGGLE: {
            const int16_t cycles = std::clamp<int16_t>(gesture_.param, 1, 4);
            const float s = std::sin(kTwoPi * static_cast<float>(cycles) * t);
            sp.steer_permille = static_cast<int16_t>(s * 700.0f);
            sp.throttle_permille = 0;
            break;
        }
        case CP_GESTURE_SUSPENSION_NOD: {
            const int16_t nods = std::clamp<int16_t>(gesture_.param, 1, 3);
            const float phase = std::fmod(t * static_cast<float>(nods), 1.0f);
            // Short forward pulse (first 40% of each nod) then brake/neutral
            sp.throttle_permille = (phase < 0.40f) ? 320 : 0;
            sp.steer_permille = 0;
            break;
        }
        case CP_GESTURE_SLY_CREEP: {
            const int16_t pct = std::clamp<int16_t>(gesture_.param, 5, 30);
            sp.throttle_permille = static_cast<int16_t>(pct * 10);
            sp.steer_permille = 0;
            break;
        }
        case CP_GESTURE_STARTLED_BACK: {
            const int16_t pct = std::clamp<int16_t>(gesture_.param, 10, 40);
            sp.throttle_permille = static_cast<int16_t>(-pct * 10);
            sp.steer_permille = 0;
            break;
        }
        case CP_GESTURE_AIR_PANIC_WIGGLE: {
            const int16_t intensity = std::clamp<int16_t>(gesture_.param, 1, 5);
            const float s = std::sin(kTwoPi * 3.0f * t);
            sp.steer_permille = static_cast<int16_t>(s * static_cast<float>(intensity) * 180.0f);
            sp.throttle_permille = 0;
            break;
        }
        case CP_GESTURE_GRUMPY_SHIMMY: {
            const int16_t reps = std::clamp<int16_t>(gesture_.param, 1, 4);
            const float s = std::sin(kTwoPi * static_cast<float>(reps) * t);
            sp.steer_permille = static_cast<int16_t>(s * 500.0f);
            sp.throttle_permille = static_cast<int16_t>(s * 150.0f);
            break;
        }
        default:
            active_ = false;
            return {};
    }

    return sp;
}

} // namespace cp::motion
