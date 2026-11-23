#include "cp_supervisor.h"

#include <stddef.h>

#define CP_SUP_SYS_FAULT_MASK ((uint16_t)(CP_FAULT_LOOP_OVERRUN | CP_FAULT_LINK_RX_OVERFLOW))
#define CP_TELEMETRY_PERIOD_MIN_MS 20
#define CP_TELEMETRY_PERIOD_MAX_MS 1000

void cp_sup_config_default(cp_sup_config_t *cfg)
{
    cp_throttle_config_default(&cfg->throttle);
    cp_steering_config_default(&cfg->steering);
    cp_batt_config_default_drive(&cfg->drive_batt);
    cp_batt_config_default_logic(&cfg->logic_batt);
    cfg->hb_timeout_ms = CP_HEARTBEAT_TIMEOUT_MS;
    cfg->telemetry_period_ms = 50;
}

static uint16_t all_faults(const cp_sup_t *s)
{
    return (uint16_t)(s->sys_faults | cp_steering_faults(&s->steering));
}

void cp_sup_init(cp_sup_t *s, const cp_sup_config_t *cfg, uint32_t now_ms, uint8_t reset_reason)
{
    s->cfg = *cfg;
    if (s->cfg.hb_timeout_ms == 0u) {
        s->cfg.hb_timeout_ms = CP_HEARTBEAT_TIMEOUT_MS;
    }
    cp_throttle_init(&s->throttle, &s->cfg.throttle, now_ms);
    cp_steering_init(&s->steering, &s->cfg.steering, now_ms);
    cp_batt_init(&s->drive_batt, &s->cfg.drive_batt, now_ms);
    cp_batt_init(&s->logic_batt, &s->cfg.logic_batt, now_ms);
    cp_evq_init(&s->evq);
    s->state = CP_STATE_BOOT;
    s->ticked = false;
    s->hb_ok = false;
    s->hb_ever = false;
    s->last_hb_ms = now_ms;
    s->motion_active = false;
    s->motion_start_ms = now_ms;
    s->motion_duration_ms = 0;
    s->sys_faults = 0;
    s->was_armed = false;
    s->drive_absent_seen = false;
    s->telemetry_period_ms = (uint16_t)cp_clamp_i32(s->cfg.telemetry_period_ms, CP_TELEMETRY_PERIOD_MIN_MS,
                                                    CP_TELEMETRY_PERIOD_MAX_MS);
    s->limit_save_pending = false;
    s->reset_reason = reset_reason;
    s->flash_req = false;
    s->flash_hold = false;
    s->flash_granted = false;
    cp_evq_push(&s->evq, now_ms, CP_EVT_BOOT, (int32_t)reset_reason);
}

/* ---------------- actions ---------------- */

static void cancel_motion(cp_sup_t *s)
{
    s->motion_active = false;
}

static void do_stop(cp_sup_t *s, uint32_t now_ms)
{
    cancel_motion(s);
    cp_throttle_stop(&s->throttle, now_ms);
    if (cp_steering_is_calibrating(&s->steering)) {
        cp_steering_abort_calibration(&s->steering, now_ms, &s->evq);
    }
    cp_steering_hold(&s->steering);
}

static void do_estop(cp_sup_t *s, uint32_t now_ms)
{
    cancel_motion(s);
    cp_throttle_stop(&s->throttle, now_ms);
    if (cp_steering_is_calibrating(&s->steering)) {
        cp_steering_abort_calibration(&s->steering, now_ms, &s->evq);
    }
    cp_steering_set_target(&s->steering, 0); /* spec 3.4: wheels to centre (no-op if uncalibrated) */
}

static void feed_heartbeat(cp_sup_t *s, uint32_t now_ms, uint32_t rx_ms)
{
    if (cp_elapsed(now_ms, rx_ms) >= 0x80000000u) {
        rx_ms = now_ms; /* reception "after" processing: clock skew between tasks, clamp */
    }
    if (cp_elapsed(now_ms, rx_ms) > s->cfg.hb_timeout_ms) {
        return; /* already stale when processed: never feeds (or restores) the watchdog */
    }
    if (s->hb_ok) {
        uint32_t back = cp_elapsed(s->last_hb_ms, rx_ms);
        if (back != 0u && back < 0x80000000u) {
            return; /* older than the last accepted heartbeat */
        }
    }
    s->last_hb_ms = rx_ms;
    if (!s->hb_ok) {
        s->hb_ok = true;
        s->hb_ever = true;
        cp_evq_push(&s->evq, now_ms, CP_EVT_HEARTBEAT_RESTORED, 0);
    }
}

/* ---------------- frame handling ---------------- */

static void nack(cp_reply_t *r, uint8_t reason)
{
    r->kind = CP_REPLY_NACK;
    r->nack_reason = reason;
}

static void handle_motion(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms, cp_reply_t *r)
{
    cp_motion_cmd_t m;
    if (!cp_motion_cmd_decode(f->payload, f->len, &m)) {
        nack(r, CP_NACK_BAD_LENGTH);
        return;
    }
    if (!cp_motion_cmd_valid(&m)) {
        nack(r, CP_NACK_BAD_VALUE);
        return;
    }
    if (cp_steering_is_calibrating(&s->steering) || s->flash_hold) {
        nack(r, CP_NACK_BUSY);
        return;
    }
    if (all_faults(s) != 0u) {
        nack(r, CP_NACK_INHIBITED);
        return;
    }
    if (cp_throttle_is_arming(&s->throttle)) {
        nack(r, CP_NACK_NOT_READY); /* ESC neutral hold: nothing moves */
        return;
    }
    if (!s->hb_ok) {
        nack(r, CP_NACK_INHIBITED);
        return;
    }
    if (m.throttle_permille != 0) {
        if (!cp_throttle_is_armed(&s->throttle)) {
            nack(r, CP_NACK_NOT_READY); /* ESC disarmed: drive pack absent */
            return;
        }
        if (cp_batt_cutoff(&s->drive_batt) || cp_batt_cutoff(&s->logic_batt)) {
            nack(r, CP_NACK_INHIBITED);
            return;
        }
        if (m.throttle_permille < 0 && s->throttle.cfg.reverse_mode == CP_REVERSE_DISABLED) {
            nack(r, CP_NACK_UNSUPPORTED);
            return;
        }
    }
    if (m.steer_permille != 0 && !cp_steering_is_calibrated(&s->steering)) {
        nack(r, CP_NACK_NOT_READY);
        return;
    }
    s->motion_active = true;
    s->motion_start_ms = now_ms;
    s->motion_duration_ms = m.duration_ms;
    cp_throttle_set_target(&s->throttle, m.throttle_permille);
    if (cp_steering_is_calibrated(&s->steering)) {
        cp_steering_set_target(&s->steering, m.steer_permille);
    }
    r->kind = CP_REPLY_ACK;
}

static void handle_service(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms, cp_reply_t *r)
{
    cp_service_t m;
    if (!cp_service_decode(f->payload, f->len, &m)) {
        nack(r, CP_NACK_BAD_LENGTH);
        return;
    }
    switch (m.op) {
    case CP_SVC_STEER_CALIBRATE:
        if (m.arg != 0) {
            nack(r, CP_NACK_BAD_VALUE);
        } else if (cp_steering_is_calibrating(&s->steering) || s->flash_hold) {
            nack(r, CP_NACK_BUSY);
        } else if (all_faults(s) != 0u || !s->hb_ok) {
            nack(r, CP_NACK_INHIBITED);
        } else {
            cancel_motion(s);
            cp_throttle_stop(&s->throttle, now_ms);
            if (cp_steering_start_calibration(&s->steering, now_ms)) {
                r->kind = CP_REPLY_ACK;
            } else {
                nack(r, CP_NACK_BUSY);
            }
        }
        break;
    case CP_SVC_CLEAR_FAULT:
        if (m.arg != 0) {
            nack(r, CP_NACK_BAD_VALUE);
        } else if (!cp_throttle_is_neutral(&s->throttle)) {
            nack(r, CP_NACK_INHIBITED);
        } else {
            uint16_t prev = all_faults(s);
            s->sys_faults = 0;
            cp_steering_clear_faults(&s->steering, now_ms);
            if (prev != 0u) {
                cp_evq_push(&s->evq, now_ms, CP_EVT_FAULT_CLEARED, (int32_t)prev);
            }
            r->kind = CP_REPLY_ACK;
        }
        break;
    case CP_SVC_SET_THROTTLE_LIMIT:
        if (m.arg < 0 || m.arg > 1000) {
            nack(r, CP_NACK_BAD_VALUE);
        } else {
            cp_throttle_set_limit(&s->throttle, (uint16_t)m.arg);
            s->limit_save_pending = true;
            r->kind = CP_REPLY_ACK;
        }
        break;
    case CP_SVC_REQUEST_INFO:
        if (m.arg != 0) {
            nack(r, CP_NACK_BAD_VALUE);
        } else {
            r->kind = CP_REPLY_ACK;
            r->send_info = true;
        }
        break;
    case CP_SVC_SET_TELEMETRY_PERIOD:
        if (m.arg < CP_TELEMETRY_PERIOD_MIN_MS || m.arg > CP_TELEMETRY_PERIOD_MAX_MS) {
            nack(r, CP_NACK_BAD_VALUE);
        } else {
            s->telemetry_period_ms = (uint16_t)m.arg;
            r->kind = CP_REPLY_ACK;
        }
        break;
    default:
        nack(r, CP_NACK_UNSUPPORTED);
        break;
    }
}

cp_reply_t cp_sup_handle_frame(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms)
{
    return cp_sup_handle_frame_at(s, f, now_ms, now_ms);
}

cp_reply_t cp_sup_handle_frame_at(cp_sup_t *s, const cp_frame_t *f, uint32_t now_ms, uint32_t rx_ms)
{
    cp_reply_t r;
    r.kind = CP_REPLY_NONE;
    r.type = f->type;
    r.seq = f->seq;
    r.nack_reason = 0;
    r.send_info = false;

    switch (f->type) {
    case CP_MSG_HEARTBEAT: {
        cp_heartbeat_t hb;
        if (!cp_heartbeat_decode(f->payload, f->len, &hb)) {
            nack(&r, CP_NACK_BAD_LENGTH); /* malformed heartbeats never feed the watchdog */
        } else {
            feed_heartbeat(s, now_ms, rx_ms);
        }
        break;
    }
    case CP_MSG_MOTION_CMD:
        handle_motion(s, f, now_ms, &r);
        break;
    case CP_MSG_GESTURE: {
        cp_gesture_t g;
        if (!cp_gesture_decode(f->payload, f->len, &g)) {
            nack(&r, CP_NACK_BAD_LENGTH);
        } else {
            nack(&r, CP_NACK_UNSUPPORTED); /* stage 2 */
        }
        break;
    }
    case CP_MSG_STOP: {
        cp_stop_t st;
        if (!cp_stop_decode(f->payload, f->len, &st)) {
            nack(&r, CP_NACK_BAD_LENGTH);
        } else {
            do_stop(s, now_ms); /* any reason value: a stop is never refused */
            r.kind = CP_REPLY_ACK;
        }
        break;
    }
    case CP_MSG_SERVICE:
        handle_service(s, f, now_ms, &r);
        break;
    case CP_MSG_TELEMETRY:
    case CP_MSG_SECTORS:
    case CP_MSG_EVENT:
    case CP_MSG_INFO:
    case CP_MSG_LOG:
    case CP_MSG_MOOD:
    case CP_MSG_FACE:
    case CP_MSG_ACK:
    case CP_MSG_NACK:
        /* Known types the S3 never accepts: ignored without a reply, so an echoing or looped-back
         * link cannot start an endless NACK ping-pong. */
        break;
    default:
        nack(&r, CP_NACK_UNKNOWN_TYPE);
        break;
    }
    return r;
}

/* ---------------- control step ---------------- */

void cp_sup_tick(cp_sup_t *s, uint32_t now_ms, const cp_sup_inputs_t *in, cp_sup_outputs_t *out)
{
    s->ticked = true;

    /* 1. Heartbeat watchdog (first, so the throttle below already sees the ESTOP). */
    if (s->hb_ok) {
        uint32_t since = cp_elapsed(now_ms, s->last_hb_ms);
        if (since > s->cfg.hb_timeout_ms) {
            s->hb_ok = false;
            cp_evq_push(&s->evq, now_ms, CP_EVT_HEARTBEAT_LOST, (int32_t)since);
            do_estop(s, now_ms);
        }
    }

    /* 2. Motion deadline. */
    if (s->motion_active && cp_elapsed(now_ms, s->motion_start_ms) >= s->motion_duration_ms) {
        s->motion_active = false;
        cp_throttle_set_target(&s->throttle, 0); /* ramp down; steering holds its target */
        cp_evq_push(&s->evq, now_ms, CP_EVT_MOTION_EXPIRED, 0);
    }

    /* 3. Batteries (load gating uses the throttle output of the previous step). */
    cp_batt_update(&s->drive_batt, now_ms, in->drive_pin_mv, cp_throttle_applied(&s->throttle),
                   cp_throttle_is_neutral(&s->throttle), &s->evq);
    cp_batt_update(&s->logic_batt, now_ms, in->logic_pin_mv, cp_throttle_applied(&s->throttle),
                   cp_throttle_is_neutral(&s->throttle), &s->evq);
    if (s->cfg.drive_batt.absent_policy == CP_BATT_ABSENT_CUTOFF) {
        bool absent = cp_batt_absent(&s->drive_batt);
        if (absent && !s->drive_absent_seen) {
            /* The ESC has no power: when it comes back it boots and needs a fresh neutral hold. */
            s->drive_absent_seen = true;
            cancel_motion(s);
            cp_throttle_disarm(&s->throttle, now_ms);
        } else if (!absent && s->drive_absent_seen) {
            s->drive_absent_seen = false;
            cp_throttle_start_arming(&s->throttle, now_ms);
        }
    }

    /* Flash hold: entered only when nothing moves, left as soon as the request is withdrawn. */
    if (!s->flash_req) {
        s->flash_hold = false;
    } else if (!s->flash_hold && !s->motion_active && cp_throttle_is_neutral(&s->throttle) &&
               cp_steering_drive(&s->steering) == 0 && !cp_steering_is_calibrating(&s->steering)) {
        s->flash_hold = true;
    }

    /* 4. Steering. */
    if (all_faults(s) != 0u && cp_steering_is_calibrating(&s->steering)) {
        cp_steering_abort_calibration(&s->steering, now_ms, &s->evq);
    }
    int16_t drive = cp_steering_update(&s->steering, now_ms, in->steer_adc_raw,
                                       all_faults(s) == 0u && !s->flash_hold, &s->evq);
    uint16_t faults = all_faults(s);
    if (faults != 0u) {
        drive = 0;
    }

    /* 5. Throttle. */
    bool inhibit = !s->hb_ok || faults != 0u || cp_batt_cutoff(&s->drive_batt) ||
                   cp_batt_cutoff(&s->logic_batt) || cp_steering_is_calibrating(&s->steering) || s->flash_hold;
    if (inhibit && s->motion_active) {
        cancel_motion(s); /* an inhibited motion never resumes */
    }
    uint16_t pulse = cp_throttle_update(&s->throttle, now_ms, inhibit);
    bool armed = cp_throttle_is_armed(&s->throttle);
    if (armed && !s->was_armed) {
        cp_evq_push(&s->evq, now_ms, CP_EVT_ESC_ARMED, 0);
    }
    s->was_armed = armed;

    /* 6. Reported state. */
    if (faults != 0u) {
        s->state = CP_STATE_FAULT;
    } else if (!armed) {
        s->state = CP_STATE_ARMING;
    } else if (!s->hb_ok) {
        s->state = CP_STATE_ESTOP;
    } else if (s->motion_active || !cp_throttle_is_neutral(&s->throttle)) {
        s->state = CP_STATE_MOVING;
    } else {
        s->state = CP_STATE_IDLE;
    }

    out->esc_pulse_us = pulse;
    out->steer_drive_permille = drive;
    s->flash_granted = s->flash_hold && pulse == s->throttle.cfg.neutral_us && drive == 0;
}

void cp_sup_set_flash_request(cp_sup_t *s, bool requested)
{
    s->flash_req = requested;
    if (!requested) {
        s->flash_hold = false;
        s->flash_granted = false;
    }
}

bool cp_sup_flash_granted(const cp_sup_t *s)
{
    return s->flash_granted;
}

bool cp_sup_flash_hold(const cp_sup_t *s)
{
    return s->flash_hold;
}

void cp_sup_raise_fault(cp_sup_t *s, uint16_t fault_bits, uint32_t now_ms)
{
    (void)now_ms;
    s->sys_faults |= (uint16_t)(fault_bits & CP_SUP_SYS_FAULT_MASK);
}

bool cp_sup_pop_event(cp_sup_t *s, cp_event_t *out)
{
    return cp_evq_pop(&s->evq, out);
}

uint8_t cp_sup_state(const cp_sup_t *s)
{
    return s->state;
}

uint8_t cp_sup_flags(const cp_sup_t *s)
{
    uint8_t f = 0;
    if (s->hb_ok) {
        f |= CP_FLAG_HEARTBEAT_OK;
    }
    if (cp_steering_is_calibrated(&s->steering)) {
        f |= CP_FLAG_STEER_CALIBRATED;
    }
    if (cp_steering_is_calibrating(&s->steering)) {
        f |= CP_FLAG_STEER_CALIBRATING;
    }
    if (cp_batt_warn(&s->drive_batt)) {
        f |= CP_FLAG_DRIVE_BATT_WARN;
    }
    if (cp_batt_cutoff(&s->drive_batt)) {
        f |= CP_FLAG_DRIVE_BATT_CUTOFF;
    }
    if (cp_batt_warn(&s->logic_batt)) {
        f |= CP_FLAG_LOGIC_BATT_WARN;
    }
    if (cp_batt_cutoff(&s->logic_batt)) {
        f |= CP_FLAG_LOGIC_BATT_CUTOFF;
    }
    if (cp_throttle_is_armed(&s->throttle)) {
        f |= CP_FLAG_ESC_ARMED;
    }
    return f;
}

uint16_t cp_sup_faults(const cp_sup_t *s)
{
    return all_faults(s);
}

void cp_sup_fill_telemetry(const cp_sup_t *s, uint32_t now_ms, cp_telemetry_t *t)
{
    t->uptime_ms = now_ms;
    t->vbat_drive_mv = cp_batt_mv(&s->drive_batt);
    t->vbat_logic_mv = cp_batt_mv(&s->logic_batt);
    t->throttle_target_permille = cp_throttle_target(&s->throttle);
    t->throttle_applied_permille = cp_throttle_applied(&s->throttle);
    t->esc_pulse_us = cp_throttle_pulse(&s->throttle);
    t->steer_target_permille = cp_steering_target(&s->steering);
    t->steer_pos_permille = cp_steering_pos(&s->steering);
    t->steer_adc_raw = cp_steering_adc_raw(&s->steering);
    t->steer_drive_permille = all_faults(s) != 0u ? 0 : cp_steering_drive(&s->steering);
    t->speed_mm_s = 0;
    t->state = s->state;
    t->flags = cp_sup_flags(s);
    t->fault_flags = all_faults(s);
}

uint16_t cp_sup_telemetry_period(const cp_sup_t *s)
{
    return s->telemetry_period_ms;
}

uint16_t cp_sup_throttle_limit(const cp_sup_t *s)
{
    return cp_throttle_get_limit(&s->throttle);
}

uint8_t cp_sup_reset_reason(const cp_sup_t *s)
{
    return s->reset_reason;
}

uint32_t cp_sup_events_dropped(const cp_sup_t *s)
{
    return s->evq.dropped;
}

bool cp_sup_load_calibration(cp_sup_t *s, const cp_steer_cal_t *cal)
{
    if (!cp_steering_set_calibration(&s->steering, cal)) {
        return false;
    }
    cp_steering_set_target(&s->steering, 0);
    return true;
}

void cp_sup_load_throttle_limit(cp_sup_t *s, uint16_t permille)
{
    cp_throttle_set_limit(&s->throttle, permille);
}

bool cp_sup_take_cal_save(cp_sup_t *s, cp_steer_cal_t *out)
{
    return cp_steering_take_cal_save(&s->steering, out);
}

bool cp_sup_take_limit_save(cp_sup_t *s, uint16_t *out)
{
    if (!s->limit_save_pending) {
        return false;
    }
    s->limit_save_pending = false;
    if (out != NULL) {
        *out = cp_throttle_get_limit(&s->throttle);
    }
    return true;
}

bool cp_sup_actuators_idle(const cp_sup_t *s)
{
    return cp_throttle_is_neutral(&s->throttle) && cp_steering_drive(&s->steering) == 0;
}
