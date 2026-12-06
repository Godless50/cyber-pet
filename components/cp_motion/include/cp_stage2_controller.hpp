#pragma once

#include <cstdint>

#include "cp_gestures.hpp"
#include "cp_proto.h"
#include "cp_reflexes.hpp"
#include "cp_supervisor.h"

namespace cp::motion {

/*
 * Stage 2 S3 Spine Controller: wraps Stage 1 `cp_sup_t` safety supervisor with
 * Stage 2 `GesturePlayer` (7 gestures) and `ReflexEngine` (lidar/ToF/cliff/IMU).
 */
class Stage2Controller {
public:
    void init(const cp_sup_config_t &cfg, uint32_t now_ms, uint8_t reset_reason) noexcept {
        cp_sup_init(&sup_, &cfg, now_ms, reset_reason);
        gestures_.reset();
        sensors_ = {};
        last_reflex_ = ReflexReason::kNone;
    }

    void update_sensors(const SensorSnapshot &s) noexcept { sensors_ = s; }

    /* Handles an incoming cp_proto frame at `rx_ms` (processes GESTURE natively in Stage 2). */
    [[nodiscard]] cp_reply_t handle_frame(const cp_frame_t &f, uint32_t now_ms, uint32_t rx_ms) noexcept {
        if (f.type == CP_MSG_STOP) {
            gestures_.cancel();
            return cp_sup_handle_frame_at(&sup_, &f, now_ms, rx_ms);
        }

        if (f.type == CP_MSG_MOTION_CMD) {
            gestures_.cancel();
            return cp_sup_handle_frame_at(&sup_, &f, now_ms, rx_ms);
        }

        if (f.type == CP_MSG_GESTURE) {
            cp_reply_t r{};
            r.type = f.type;
            r.seq = f.seq;

            cp_gesture_t g{};
            if (!cp_gesture_decode(f.payload, f.len, &g)) {
                r.kind = CP_REPLY_NACK;
                r.nack_reason = CP_NACK_BAD_LENGTH;
                return r;
            }
            if (!sup_.hb_ok || sup_.state == CP_STATE_FAULT || sup_.state == CP_STATE_ESTOP) {
                r.kind = CP_REPLY_NACK;
                r.nack_reason = CP_NACK_INHIBITED;
                return r;
            }
            if (sup_.state == CP_STATE_ARMING || !cp_sup_is_ready_for_motion(&sup_)) {
                r.kind = CP_REPLY_NACK;
                r.nack_reason = CP_NACK_NOT_READY;
                return r;
            }
            if (!gestures_.start(g, now_ms)) {
                r.kind = CP_REPLY_NACK;
                r.nack_reason = CP_NACK_BAD_VALUE;
                return r;
            }
            r.kind = CP_REPLY_ACK;
            return r;
        }

        return cp_sup_handle_frame_at(&sup_, &f, now_ms, rx_ms);
    }

    /* 200 Hz control tick: evaluates active gesture -> applies safety reflexes -> drives cp_sup_tick(). */
    void tick(uint32_t now_ms, const cp_sup_inputs_t &in, cp_sup_outputs_t &out) noexcept {
        if (gestures_.is_active()) {
            if (!sup_.hb_ok || sup_.state == CP_STATE_FAULT || sup_.state == CP_STATE_ESTOP) {
                gestures_.cancel();
            } else {
                const MotionSetpoint sp = gestures_.step(now_ms);
                if (sp.active) {
                    int16_t thr = sp.throttle_permille;
                    int16_t str = sp.steer_permille;
                    reflexes_.filter_command(sensors_, thr, str, last_reflex_);

                    // Feed filtered setpoint into supervisor via synthetic MOTION_CMD for 50 ms.
                    cp_motion_cmd_t cmd{thr, str, 50u};
                    cp_frame_t synth{};
                    synth.type = CP_MSG_MOTION_CMD;
                    synth.seq = 0u;
                    synth.len = static_cast<uint8_t>(cp_motion_cmd_encode(&cmd, synth.payload));
                    (void)cp_sup_handle_frame_at(&sup_, &synth, now_ms, now_ms);
                }
            }
        } else {
            // Even without active gesture, reflexes check current target throttle.
            int16_t thr = sup_.throttle.target_permille;
            int16_t str = sup_.steering.target;
            reflexes_.filter_command(sensors_, thr, str, last_reflex_);
            if (thr == 0 && sup_.throttle.target_permille != 0) {
                cp_stop_t stop{CP_STOP_UPPER_SAFETY};
                cp_frame_t sf{};
                sf.type = CP_MSG_STOP;
                sf.len = static_cast<uint8_t>(cp_stop_encode(&stop, sf.payload));
                (void)cp_sup_handle_frame_at(&sup_, &sf, now_ms, now_ms);
            }
        }

        cp_sup_tick(&sup_, now_ms, &in, &out);
    }

    [[nodiscard]] const cp_sup_t &supervisor() const noexcept { return sup_; }
    [[nodiscard]] cp_sup_t &supervisor_mut() noexcept { return sup_; }
    [[nodiscard]] ReflexReason last_reflex() const noexcept { return last_reflex_; }
    [[nodiscard]] bool gesture_active() const noexcept { return gestures_.is_active(); }

private:
    static bool cp_sup_is_ready_for_motion(const cp_sup_t *s) noexcept {
        return s->steering.calibrated && (s->state == CP_STATE_IDLE || s->state == CP_STATE_MOVING);
    }

    cp_sup_t sup_{};
    GesturePlayer gestures_{};
    ReflexEngine reflexes_{};
    SensorSnapshot sensors_{};
    ReflexReason last_reflex_ = ReflexReason::kNone;
};

} // namespace cp::motion
