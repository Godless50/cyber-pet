#pragma once

#include <cstdint>

namespace cp::agent {

enum class FrustrationEvent : uint8_t {
    kRequestIgnored = 0,     // >20s without fulfilling request while person present
    kLiftedAfterWarning,     // picked up after asking to stay on the floor
    kStopIgnoredByChild,     // child ignored "stop"
    kCalmedDown              // explicit positive interaction / plugged to charger
};

/*
 * Deterministic frustration counter (0..4) living on P4 #2 (never invented by the LLM).
 * Decays by 1 every 2 minutes (120,000 ms) without stimuli down to the battery-driven floor.
 */
class FrustrationModel {
public:
    static constexpr uint8_t kMaxLevel = 4u;
    static constexpr uint32_t kDecayPeriodMs = 120000u;

    void reset(uint32_t now_ms = 0u) noexcept {
        level_ = 0u;
        battery_floor_ = 0u;
        last_stimulus_ms_ = now_ms;
    }

    void update_battery(int16_t battery_pct, uint32_t now_ms) noexcept {
        const uint8_t new_floor = (battery_pct >= 0 && battery_pct < 25) ? 1u : 0u;
        battery_floor_ = new_floor;
        if (level_ < battery_floor_) {
            level_ = battery_floor_;
            last_stimulus_ms_ = now_ms;
        }
    }

    void on_event(FrustrationEvent ev, uint32_t now_ms) noexcept {
        last_stimulus_ms_ = now_ms;
        if (ev == FrustrationEvent::kCalmedDown) {
            level_ = battery_floor_;
            return;
        }
        if (level_ < kMaxLevel) {
            ++level_;
        }
    }

    void tick(uint32_t now_ms) noexcept {
        if (level_ <= battery_floor_) {
            last_stimulus_ms_ = now_ms;
            return;
        }
        while (level_ > battery_floor_ && (now_ms - last_stimulus_ms_) >= kDecayPeriodMs) {
            --level_;
            last_stimulus_ms_ += kDecayPeriodMs;
        }
    }

    [[nodiscard]] uint8_t level() const noexcept { return level_; }

    [[nodiscard]] const char *hint_ru() const noexcept {
        switch (level_) {
            case 0:
            case 1: return "обычное настроение";
            case 2: return "слегка ворчишь, вежливо повторяешь просьбу";
            case 3: return "раздражён, предлагаешь сделку (зарядка/пол в обмен на игру)";
            case 4: return "коротко отказываешь в игре до выполнения просьбы, но без грубости";
            default: return "обычное настроение";
        }
    }

private:
    uint8_t level_ = 0u;
    uint8_t battery_floor_ = 0u;
    uint32_t last_stimulus_ms_ = 0u;
};

enum class DailyMode : uint8_t {
    kDay = 0,
    kNightQuiet,   // 23:00..07:00 and nobody present -> sleep
    kNightAwake,   // 23:00..07:00 and person detected -> whisper mode
    kLowBattery    // drive battery critical
};

/*
 * Deterministic daily rhythm & boredom/initiative FSM.
 * Decides WHEN to initiate contact (15..40 min random interval, hourly rate cap);
 * the LLM decides WHAT to say and do.
 */
class AutonomyFsm {
public:
    static constexpr uint32_t kMinBoredomMs = 15u * 60u * 1000u;
    static constexpr uint32_t kMaxBoredomMs = 40u * 60u * 1000u;
    static constexpr uint32_t kHourMs = 60u * 60u * 1000u;
    static constexpr uint8_t kMaxInitiativesPerHour = 3u;

    void reset(uint32_t now_ms = 0u, uint32_t seed = 0x13572468u) noexcept {
        rng_ = seed == 0u ? 0x13572468u : seed;
        last_activity_ms_ = now_ms;
        hour_window_start_ms_ = now_ms;
        initiatives_in_hour_ = 0u;
        next_boredom_ms_ = pick_boredom_interval_ms();
    }

    void on_interaction(uint32_t now_ms) noexcept {
        last_activity_ms_ = now_ms;
        next_boredom_ms_ = pick_boredom_interval_ms();
    }

    [[nodiscard]] static DailyMode compute_mode(int8_t hour, bool person_present, int16_t battery_pct) noexcept {
        if (battery_pct >= 0 && battery_pct <= 10) {
            return DailyMode::kLowBattery;
        }
        if (hour >= 0 && (hour >= 23 || hour < 7)) {
            return person_present ? DailyMode::kNightAwake : DailyMode::kNightQuiet;
        }
        return DailyMode::kDay;
    }

    /*
     * Returns true once when boredom timer fires and hourly rate cap permits an initiative.
     * Automatically resets the timer and increments the hourly counter.
     */
    [[nodiscard]] bool poll_initiative(uint32_t now_ms, DailyMode mode, bool person_present) noexcept {
        if (mode == DailyMode::kNightQuiet || !person_present) {
            return false;
        }
        if ((now_ms - hour_window_start_ms_) >= kHourMs) {
            hour_window_start_ms_ = now_ms;
            initiatives_in_hour_ = 0u;
        }
        if (initiatives_in_hour_ >= kMaxInitiativesPerHour) {
            return false;
        }
        if ((now_ms - last_activity_ms_) >= next_boredom_ms_) {
            last_activity_ms_ = now_ms;
            ++initiatives_in_hour_;
            next_boredom_ms_ = pick_boredom_interval_ms();
            return true;
        }
        return false;
    }

    [[nodiscard]] uint32_t next_boredom_ms() const noexcept { return next_boredom_ms_; }

private:
    uint32_t pick_boredom_interval_ms() noexcept {
        // Xorshift32 for deterministic, allocation-free jitter in [15 min .. 40 min].
        uint32_t x = rng_;
        x ^= x << 13u;
        x ^= x >> 17u;
        x ^= x << 5u;
        rng_ = x;
        const uint32_t span = kMaxBoredomMs - kMinBoredomMs;
        return kMinBoredomMs + (x % (span + 1u));
    }

    uint32_t rng_ = 0x13572468u;
    uint32_t last_activity_ms_ = 0u;
    uint32_t next_boredom_ms_ = kMinBoredomMs;
    uint32_t hour_window_start_ms_ = 0u;
    uint8_t initiatives_in_hour_ = 0u;
};

} // namespace cp::agent
