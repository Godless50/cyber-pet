#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "cp_proto.h"
#include "cph_contract.h"
#include "cph_prompt.h"

namespace cp::voice {

/*
 * Compact visual scene summary received from P4 #1 (Vision) via CP_MSG_FACE (0x21, 6 bytes):
 *   [face_count:u8][flags:u8][azimuth_deg:i8][maturity_pct:u8][person_id:u16 LE]
 * flags bit 0: child_present_nearby
 */
struct VisualSceneState {
    uint8_t face_count = 0u;
    bool child_present_nearby = false;
    int8_t azimuth_deg = 0;        // -90..+90 deg relative to robot front
    uint8_t maturity_pct = 0u;     // 0..100 -> 0.0..1.0
    uint16_t person_id = 0u;       // 0 = unknown person
};

inline constexpr std::size_t kFacePayloadLen = 6u;
inline constexpr uint8_t kFaceFlagChildNearby = 1u << 0;

/*
 * Bridges ESP32-S3 telemetry/events and P4 #1 visual scene state (cp_proto) with AI Harness.
 *
 * Safety invariants (spec 3.1, 9.6, review M3):
 *   1. If S3 telemetry is absent or older than `kTelemetryStaleMs`, `motion_inhibited = true`.
 *   2. If P4 #1 vision data is absent/stale or person_id == 0, speaker is treated as unknown
 *      (child-safe default per spec 9.6).
 */
class RobotBridge {
public:
    static constexpr uint32_t kTelemetryStaleMs = 1000u;
    static constexpr uint32_t kVisionStaleMs = 2000u;
    static constexpr uint16_t kLipo2sEmptyMv = 6600u;
    static constexpr uint16_t kLipo2sFullMv = 8400u;

    void reset() noexcept {
        has_telemetry_ = false;
        last_telemetry_ms_ = 0u;
        telemetry_ = {};
        has_vision_ = false;
        last_vision_ms_ = 0u;
        vision_ = {};
        lifted_ = false;
        tx_seq_ = 0u;
        vision_seq_ = 0u;
    }

    void on_telemetry(const cp_telemetry_t &t, uint32_t now_ms) noexcept {
        telemetry_ = t;
        has_telemetry_ = true;
        last_telemetry_ms_ = now_ms;
    }

    bool on_face_payload(std::span<const uint8_t> payload, uint32_t now_ms) noexcept {
        if (payload.size() != kFacePayloadLen) {
            return false;
        }
        VisualSceneState s{};
        s.face_count = payload[0];
        s.child_present_nearby = (payload[1] & kFaceFlagChildNearby) != 0u;
        s.azimuth_deg = static_cast<int8_t>(payload[2]);
        s.maturity_pct = payload[3] > 100u ? 100u : payload[3];
        s.person_id = static_cast<uint16_t>(payload[4]) |
                      static_cast<uint16_t>(static_cast<uint16_t>(payload[5]) << 8u);
        vision_ = s;
        has_vision_ = true;
        last_vision_ms_ = now_ms;
        return true;
    }

    void set_lifted(bool lifted) noexcept { lifted_ = lifted; }

    [[nodiscard]] bool telemetry_fresh(uint32_t now_ms) const noexcept {
        return has_telemetry_ && (now_ms - last_telemetry_ms_) <= kTelemetryStaleMs;
    }

    [[nodiscard]] bool vision_fresh(uint32_t now_ms) const noexcept {
        return has_vision_ && (now_ms - last_vision_ms_) <= kVisionStaleMs;
    }

    [[nodiscard]] VisualSceneState last_vision() const noexcept { return vision_; }

    [[nodiscard]] static int16_t lipo2s_mv_to_pct(uint16_t mv) noexcept {
        if (mv < 4500u) {
            return -1; // battery absent or unpowered
        }
        if (mv <= kLipo2sEmptyMv) {
            return 0;
        }
        if (mv >= kLipo2sFullMv) {
            return 100;
        }
        const uint32_t num = static_cast<uint32_t>(mv - kLipo2sEmptyMv) * 100u;
        return static_cast<int16_t>(num / (kLipo2sFullMv - kLipo2sEmptyMv));
    }

    /* Builds cph_context_t for one LLM turn from current S3 telemetry, P4 #1 vision, and time. */
    [[nodiscard]] cph_context_t build_context(uint32_t now_ms, int8_t hour = -1, int8_t minute = 0) const noexcept {
        cph_context_t ctx = cph_context_default();
        ctx.hour = hour;
        ctx.minute = minute;
        ctx.lifted = lifted_;

        if (vision_fresh(now_ms) && vision_.face_count > 0u) {
            ctx.child_present_nearby = vision_.child_present_nearby;
            ctx.speaker_maturity = static_cast<float>(vision_.maturity_pct) / 100.0f;
        }

        if (!telemetry_fresh(now_ms)) {
            ctx.battery_pct = -1;
            ctx.moving = false;
            ctx.motion_inhibited = true;
            return ctx;
        }

        ctx.battery_pct = lipo2s_mv_to_pct(telemetry_.vbat_drive_mv);
        ctx.moving = (telemetry_.state == CP_STATE_MOVING) || (telemetry_.throttle_applied_permille != 0);

        const bool state_ok = (telemetry_.state == CP_STATE_IDLE || telemetry_.state == CP_STATE_MOVING);
        const bool hb_ok = (telemetry_.flags & CP_FLAG_HEARTBEAT_OK) != 0u;
        const bool esc_armed = (telemetry_.flags & CP_FLAG_ESC_ARMED) != 0u;
        const bool batt_cutoff =
            ((telemetry_.flags & CP_FLAG_DRIVE_BATT_CUTOFF) != 0u) ||
            ((telemetry_.flags & CP_FLAG_LOGIC_BATT_CUTOFF) != 0u);
        const bool faulted = (telemetry_.fault_flags != 0u);

        ctx.motion_inhibited = (!state_ok || !hb_ok || !esc_armed || batt_cutoff || faulted);
        return ctx;
    }

    /* Encodes a CP_MSG_HEARTBEAT frame into `out`. Returns frame bytes or 0 on error. */
    [[nodiscard]] std::size_t encode_heartbeat(uint32_t uptime_ms, std::span<uint8_t> out) noexcept {
        cp_heartbeat_t hb{};
        hb.sender_uptime_ms = uptime_ms;
        std::array<uint8_t, CP_LEN_HEARTBEAT> payload{};
        const std::size_t plen = cp_heartbeat_encode(&hb, payload.data());
        return cp_frame_encode(CP_MSG_HEARTBEAT, tx_seq_++, payload.data(), plen, out.data(), out.size());
    }

    /* Encodes a validated harness motion step as a CP_MSG_GESTURE frame for S3. */
    [[nodiscard]] std::size_t encode_gesture(const cph_motion_step_t &step, std::span<uint8_t> out) noexcept {
        cp_gesture_t g{};
        g.gesture_id = step.gesture_id;
        g.param = step.param;
        g.duration_ms = step.duration_ms;
        std::array<uint8_t, CP_LEN_GESTURE> payload{};
        const std::size_t plen = cp_gesture_encode(&g, payload.data());
        return cp_frame_encode(CP_MSG_GESTURE, tx_seq_++, payload.data(), plen, out.data(), out.size());
    }

    /* Encodes an immediate CP_MSG_STOP frame for S3. */
    [[nodiscard]] std::size_t encode_stop(cp_stop_reason_t reason, std::span<uint8_t> out) noexcept {
        cp_stop_t s{};
        s.reason = static_cast<uint8_t>(reason);
        std::array<uint8_t, CP_LEN_STOP> payload{};
        const std::size_t plen = cp_stop_encode(&s, payload.data());
        return cp_frame_encode(CP_MSG_STOP, tx_seq_++, payload.data(), plen, out.data(), out.size());
    }

    /*
     * Encodes CP_MSG_MOOD for P4 #1 (Vision / Eyes):
     * [mood:u8][r:u8][g:u8][b:u8] (4 bytes payload, aligned with ADR-015 / spec 8.2).
     */
    [[nodiscard]] std::size_t encode_mood(cph_mood_t mood, uint8_t r, uint8_t g, uint8_t b,
                                          std::span<uint8_t> out) noexcept {
        const std::array<uint8_t, 4> payload{
            static_cast<uint8_t>(mood), r, g, b
        };
        return cp_frame_encode(CP_MSG_MOOD, vision_seq_++, payload.data(), payload.size(), out.data(), out.size());
    }

    [[nodiscard]] const cp_telemetry_t &last_telemetry() const noexcept { return telemetry_; }

private:
    bool has_telemetry_ = false;
    uint32_t last_telemetry_ms_ = 0u;
    cp_telemetry_t telemetry_{};
    bool has_vision_ = false;
    uint32_t last_vision_ms_ = 0u;
    VisualSceneState vision_{};
    bool lifted_ = false;
    uint8_t tx_seq_ = 0u;
    uint8_t vision_seq_ = 0u;
};

} // namespace cp::voice
