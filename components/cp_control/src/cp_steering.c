#include "cp_steering.h"

#include <stddef.h>

#define CP_STEER_MAX_DT_MS 50u

void cp_steering_config_default(cp_steering_config_t *c)
{
    c->adc_full_scale = 4095;
    c->adc_rail_low = 40;
    c->adc_rail_high = 4055;
    c->filter_alpha_permille = 400;
    c->right_is_adc_high = true;
    c->soft_margin_permille = 50;
    c->min_span_adc = 300;
    c->kp = 3.0f;
    c->ki = 0.0f;
    c->kd = 0.0f;
    c->duty_limit_permille = 500;
    c->min_duty_permille = 120;
    c->deadband_permille = 15;
    c->resettle_permille = 30;
    c->give_up_band_permille = 40;
    c->give_up_ms = 250;
    c->stall_duty_permille = 250;
    c->stall_delta_adc = 10;
    c->stall_ms = 500;
    c->range_excursion_adc = 200;
    c->range_persist_ms = 50;
    c->cal_duty_permille = 250;
    c->cal_still_delta_adc = 20;
    c->cal_still_ms = 300;
    c->cal_timeout_ms = 4000;
    c->cal_min_move_adc = 30;
    c->cal_pause_ms = 150;
    c->cal_center_timeout_ms = 2000;
    c->stall_low_ms = 1500;
    c->progress_delta_adc = 15;
    c->motion_block_ms = 50;
    c->drive_budget_ms = 3000;
    c->budget_credit_ms_per_100adc = 200;
}

static void sanitise(cp_steering_config_t *c)
{
    if (c->adc_full_scale == 0u) {
        c->adc_full_scale = 4095u;
    }
    if (c->adc_rail_high > c->adc_full_scale) {
        c->adc_rail_high = c->adc_full_scale;
    }
    if (c->adc_rail_low >= c->adc_rail_high) {
        c->adc_rail_low = 0u;
        c->adc_rail_high = c->adc_full_scale;
    }
    if (c->filter_alpha_permille == 0u || c->filter_alpha_permille > 1000u) {
        c->filter_alpha_permille = 1000u;
    }
    if (c->soft_margin_permille > 400u) {
        c->soft_margin_permille = 400u;
    }
    if (c->min_span_adc < 10u) {
        c->min_span_adc = 10u;
    }
    if (c->kp < 0.0f) {
        c->kp = 0.0f;
    }
    if (c->ki < 0.0f) {
        c->ki = 0.0f;
    }
    if (c->kd < 0.0f) {
        c->kd = 0.0f;
    }
    if (c->duty_limit_permille > 1000u) {
        c->duty_limit_permille = 1000u;
    }
    if (c->min_duty_permille > c->duty_limit_permille) {
        c->min_duty_permille = c->duty_limit_permille;
    }
    if (c->cal_duty_permille > c->duty_limit_permille) {
        c->cal_duty_permille = c->duty_limit_permille;
    }
    if (c->resettle_permille < c->deadband_permille) {
        c->resettle_permille = c->deadband_permille;
    }
    if (c->give_up_band_permille < c->deadband_permille) {
        c->give_up_band_permille = c->deadband_permille;
    }
    if (c->stall_ms == 0u) {
        c->stall_ms = 1u;
    }
    if (c->cal_still_ms == 0u) {
        c->cal_still_ms = 1u;
    }
    if (c->motion_block_ms < 10u) {
        c->motion_block_ms = 10u;
    }
    /* the still window must fit into the 8-block history (7 block distances) */
    if ((uint32_t)c->motion_block_ms * 7u < c->cal_still_ms) {
        c->motion_block_ms = (uint16_t)((c->cal_still_ms + 6u) / 7u);
    }
    if (c->progress_delta_adc == 0u) {
        c->progress_delta_adc = 1u;
    }
    if (c->stall_low_ms < c->stall_ms) {
        c->stall_low_ms = c->stall_ms;
    }
    if (c->drive_budget_ms < c->stall_ms) {
        c->drive_budget_ms = c->stall_ms;
    }
}

void cp_steering_init(cp_steering_t *s, const cp_steering_config_t *cfg, uint32_t now_ms)
{
    s->cfg = *cfg;
    sanitise(&s->cfg);
    s->raw_hist[0] = s->raw_hist[1] = s->raw_hist[2] = 0;
    s->raw_count = 0;
    s->adc_raw = 0;
    s->adc_f = 0.0f;
    s->have_sample = false;
    s->calibrated = false;
    s->cal.adc_lo = 0;
    s->cal.adc_hi = 0;
    s->cal.polarity = 1;
    s->prev_calibrated = false;
    s->prev_cal = s->cal;
    s->cal_save_pending = false;
    s->soft_c = 0.0f;
    s->soft_half = 1.0f;
    s->target = 0;
    s->pos = 0.0f;
    s->prev_pos = 0.0f;
    s->have_prev_pos = false;
    s->integ = 0.0f;
    s->settled = false;
    s->settle_target = 0;
    s->settle_pos = 0.0f;
    s->progress_ref = 0.0f;
    s->progress_ms = now_ms;
    s->drive = 0;
    s->stall_ref_adc = 0.0f;
    s->stall_ms = now_ms;
    s->range_bad = false;
    s->range_since_ms = now_ms;
    s->faults = 0;
    s->cal_phase = CP_CAL_IDLE;
    s->cal_phase_ms = now_ms;
    s->cal_still_ref = 0.0f;
    s->cal_still_ms = now_ms;
    s->cal_leg_start = 0.0f;
    s->cal_end_a = s->cal_end_b = s->cal_end_c = 0.0f;
    s->last_cal_result = CP_STEER_CAL_OK;
    s->have_last = false;
    s->last_ms = now_ms;
    s->last_med = 0;
    s->blk_sum = 0.0f;
    s->blk_n = 0;
    s->blk_start_ms = now_ms;
    for (int i = 0; i < 8; i++) {
        s->blk_hist[i] = 0.0f;
    }
    s->blk_valid = 0;
    s->blk_new = false;
    s->prog_active = false;
    s->prog_best = 0.0f;
    s->prog_ms = now_ms;
    s->prog_target = 0;
    s->budget_ms = 0;
}

/* ---------------- calibration data ---------------- */

static bool cal_valid(const cp_steering_t *s, const cp_steer_cal_t *cal)
{
    if (cal == NULL) {
        return false;
    }
    if (cal->polarity != 1 && cal->polarity != -1) {
        return false;
    }
    if (cal->adc_lo >= cal->adc_hi) {
        return false;
    }
    if ((uint32_t)(cal->adc_hi - cal->adc_lo) < s->cfg.min_span_adc) {
        return false;
    }
    if (cal->adc_lo < s->cfg.adc_rail_low || cal->adc_hi > s->cfg.adc_rail_high) {
        return false;
    }
    return true;
}

static void derive(cp_steering_t *s)
{
    float span = (float)s->cal.adc_hi - (float)s->cal.adc_lo;
    float m = span * (float)s->cfg.soft_margin_permille / 1000.0f;
    float lo = (float)s->cal.adc_lo + m;
    float hi = (float)s->cal.adc_hi - m;
    s->soft_c = (lo + hi) * 0.5f;
    s->soft_half = (hi - lo) * 0.5f;
    if (s->soft_half < 1.0f) {
        s->soft_half = 1.0f;
    }
}

static float pos_from_adc(const cp_steering_t *s, float adc)
{
    float p = (adc - s->soft_c) / s->soft_half * 1000.0f;
    return s->cfg.right_is_adc_high ? p : -p;
}

float cp_steering_pos_to_adc(const cp_steering_t *s, float pos_permille)
{
    if (!s->calibrated) {
        return 0.0f;
    }
    float q = s->cfg.right_is_adc_high ? pos_permille : -pos_permille;
    return s->soft_c + q * s->soft_half / 1000.0f;
}

/* Position-space command (+ = towards +position) -> signed motor duty. */
static int16_t to_motor(const cp_steering_t *s, float u)
{
    float adc_dir = s->cfg.right_is_adc_high ? u : -u;
    float duty = adc_dir * (float)s->cal.polarity;
    return (int16_t)cp_round_f(duty);
}

static void reset_loop(cp_steering_t *s, uint32_t now_ms)
{
    s->integ = 0.0f;
    s->settled = false;
    s->have_prev_pos = false;
    s->progress_ref = s->pos;
    s->progress_ms = now_ms;
    s->stall_ref_adc = s->adc_f;
    s->stall_ms = now_ms;
    s->prog_active = false;
}

bool cp_steering_set_calibration(cp_steering_t *s, const cp_steer_cal_t *cal)
{
    if (!cal_valid(s, cal) || s->cal_phase != CP_CAL_IDLE) {
        return false;
    }
    s->cal = *cal;
    s->calibrated = true;
    derive(s);
    s->target = 0;
    s->settled = false;
    s->integ = 0.0f;
    s->have_prev_pos = false;
    if (s->have_sample) {
        s->pos = pos_from_adc(s, s->adc_f);
    }
    return true;
}

bool cp_steering_get_calibration(const cp_steering_t *s, cp_steer_cal_t *out)
{
    if (!s->calibrated || out == NULL) {
        return false;
    }
    *out = s->cal;
    return true;
}

bool cp_steering_take_cal_save(cp_steering_t *s, cp_steer_cal_t *out)
{
    if (!s->cal_save_pending || !s->calibrated) {
        return false;
    }
    s->cal_save_pending = false;
    if (out != NULL) {
        *out = s->cal;
    }
    return true;
}

bool cp_steering_is_calibrated(const cp_steering_t *s)
{
    return s->calibrated && s->cal_phase == CP_CAL_IDLE;
}

bool cp_steering_is_calibrating(const cp_steering_t *s)
{
    return s->cal_phase != CP_CAL_IDLE;
}

uint8_t cp_steering_last_cal_result(const cp_steering_t *s)
{
    return s->last_cal_result;
}

/* ---------------- calibration run ---------------- */

bool cp_steering_start_calibration(cp_steering_t *s, uint32_t now_ms)
{
    if (s->cal_phase != CP_CAL_IDLE || s->faults != 0u) {
        return false;
    }
    s->prev_calibrated = s->calibrated;
    s->prev_cal = s->cal;
    s->calibrated = false;
    s->cal_save_pending = false;
    s->cal_phase = CP_CAL_SETTLE;
    s->cal_phase_ms = now_ms;
    s->drive = 0;
    reset_loop(s, now_ms);
    return true;
}

static void cal_fail(cp_steering_t *s, uint32_t now_ms, cp_evq_t *evq, cp_steer_cal_result_t code)
{
    s->cal_phase = CP_CAL_IDLE;
    /* Keep the previous good calibration (what a reboot would load from NVS); the latched fault
     * still blocks the drive until CLEAR_FAULT. */
    s->calibrated = s->prev_calibrated;
    s->cal = s->prev_cal;
    if (s->calibrated) {
        derive(s);
        s->pos = pos_from_adc(s, s->adc_f);
        s->target = (int16_t)cp_clamp_i32(cp_round_f(s->pos), -1000, 1000);
    }
    s->drive = 0;
    s->last_cal_result = (uint8_t)code;
    s->faults |= CP_FAULT_STEER_CALIB_FAILED;
    reset_loop(s, now_ms);
    cp_evq_push(evq, now_ms, CP_EVT_STEER_CALIB_FAILED, (int32_t)code);
}

void cp_steering_abort_calibration(cp_steering_t *s, uint32_t now_ms, cp_evq_t *evq)
{
    if (s->cal_phase == CP_CAL_IDLE) {
        return;
    }
    s->cal_phase = CP_CAL_IDLE;
    s->drive = 0;
    s->last_cal_result = CP_STEER_CAL_ABORTED;
    s->calibrated = s->prev_calibrated;
    s->cal = s->prev_cal;
    if (s->calibrated) {
        derive(s);
        s->pos = pos_from_adc(s, s->adc_f);
        s->target = (int16_t)cp_clamp_i32(cp_round_f(s->pos), -1000, 1000);
    } else {
        s->target = 0;
    }
    reset_loop(s, now_ms);
    cp_evq_push(evq, now_ms, CP_EVT_STEER_CALIB_FAILED, (int32_t)CP_STEER_CAL_ABORTED);
}

static void cal_begin_leg(cp_steering_t *s, cp_cal_phase_t leg, uint32_t now_ms)
{
    s->cal_phase = leg;
    s->cal_phase_ms = now_ms;
    s->cal_leg_start = s->adc_f;
    s->cal_still_ref = s->adc_f;
    s->cal_still_ms = now_ms;
    s->blk_valid = 0; /* compare only blocks of this leg */
}

/* Returns true when the leg has come to rest; *timeout set when the leg ran too long.
 * Still = net movement of the block averages over cal_still_ms below cal_still_delta_adc. */
static bool cal_leg_still(cp_steering_t *s, uint32_t now_ms, bool *timeout)
{
    uint32_t need = (s->cfg.cal_still_ms + s->cfg.motion_block_ms - 1u) / s->cfg.motion_block_ms;
    *timeout = false;
    if (need < 1u) {
        need = 1u;
    }
    if (need > 7u) {
        need = 7u;
    }
    if (s->blk_new && s->blk_valid > need &&
        cp_absf(s->blk_hist[0] - s->blk_hist[need]) < (float)s->cfg.cal_still_delta_adc) {
        return true;
    }
    if (cp_elapsed(now_ms, s->cal_phase_ms) >= s->cfg.cal_timeout_ms) {
        *timeout = true;
    }
    return false;
}

static float signf_(float v)
{
    return v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f);
}

static int16_t control_step(cp_steering_t *s, uint32_t now_ms, uint32_t dt_ms);

/* Evaluates the three legs. Returns CP_STEER_CAL_OK and fills the calibration on success. */
static cp_steer_cal_result_t cal_evaluate(cp_steering_t *s, cp_steer_cal_t *out)
{
    float ma = s->cal_end_a - s->cal_leg_start; /* cal_leg_start still holds leg A's start here */
    float mb = s->cal_end_b - s->cal_end_a;
    float mc = s->cal_end_c - s->cal_end_b;
    float min_move = (float)s->cfg.cal_min_move_adc;
    if (cp_absf(mb) < min_move || cp_absf(mc) < min_move) {
        return CP_STEER_CAL_NO_MOVEMENT;
    }
    if (signf_(mb) == signf_(mc)) {
        return CP_STEER_CAL_INCONSISTENT;
    }
    if (cp_absf(ma) >= min_move && signf_(ma) != signf_(mc)) {
        return CP_STEER_CAL_INCONSISTENT;
    }
    float lo = s->cal_end_b < s->cal_end_c ? s->cal_end_b : s->cal_end_c;
    float hi = s->cal_end_b < s->cal_end_c ? s->cal_end_c : s->cal_end_b;
    if (hi - lo < (float)s->cfg.min_span_adc) {
        return CP_STEER_CAL_SPAN_TOO_SMALL;
    }
    out->adc_lo = (uint16_t)cp_round_f(lo);
    out->adc_hi = (uint16_t)cp_round_f(hi);
    out->polarity = (int8_t)(mc > 0.0f ? 1 : -1);
    if (!cal_valid(s, out)) {
        /* Only reachable through rounding at the configured limits; treat as too small. */
        return CP_STEER_CAL_SPAN_TOO_SMALL;
    }
    return CP_STEER_CAL_OK;
}

static int16_t cal_step(cp_steering_t *s, uint32_t now_ms, uint32_t dt_ms, cp_evq_t *evq)
{
    int16_t duty = 0;
    bool timeout = false;
    bool rail = s->adc_f < (float)s->cfg.adc_rail_low || s->adc_f > (float)s->cfg.adc_rail_high;

    if (rail) {
        cal_fail(s, now_ms, evq, CP_STEER_CAL_ADC_RAIL);
        return 0;
    }
    switch (s->cal_phase) {
    case CP_CAL_SETTLE:
        if (cp_elapsed(now_ms, s->cal_phase_ms) >= s->cfg.cal_pause_ms) {
            cal_begin_leg(s, CP_CAL_LEG_A, now_ms);
        }
        break;
    case CP_CAL_LEG_A:
        duty = (int16_t)s->cfg.cal_duty_permille;
        if (cal_leg_still(s, now_ms, &timeout)) {
            s->cal_end_a = s->adc_f;
            s->cal_phase = CP_CAL_PAUSE_1;
            s->cal_phase_ms = now_ms;
            duty = 0;
        } else if (timeout) {
            cal_fail(s, now_ms, evq, CP_STEER_CAL_TIMEOUT_POS);
            return 0;
        }
        break;
    case CP_CAL_PAUSE_1:
        if (cp_elapsed(now_ms, s->cal_phase_ms) >= s->cfg.cal_pause_ms) {
            float start_a = s->cal_leg_start;
            cal_begin_leg(s, CP_CAL_LEG_B, now_ms);
            s->cal_leg_start = start_a; /* keep leg A's start for the evaluation */
        }
        break;
    case CP_CAL_LEG_B:
        duty = (int16_t)-(int16_t)s->cfg.cal_duty_permille;
        if (cal_leg_still(s, now_ms, &timeout)) {
            s->cal_end_b = s->adc_f;
            s->cal_phase = CP_CAL_PAUSE_2;
            s->cal_phase_ms = now_ms;
            duty = 0;
        } else if (timeout) {
            cal_fail(s, now_ms, evq, CP_STEER_CAL_TIMEOUT_NEG);
            return 0;
        }
        break;
    case CP_CAL_PAUSE_2:
        if (cp_elapsed(now_ms, s->cal_phase_ms) >= s->cfg.cal_pause_ms) {
            float start_a = s->cal_leg_start;
            cal_begin_leg(s, CP_CAL_LEG_C, now_ms);
            s->cal_leg_start = start_a;
        }
        break;
    case CP_CAL_LEG_C:
        duty = (int16_t)s->cfg.cal_duty_permille;
        if (cal_leg_still(s, now_ms, &timeout)) {
            cp_steer_cal_t cal;
            cp_steer_cal_result_t r;
            s->cal_end_c = s->adc_f;
            r = cal_evaluate(s, &cal);
            if (r != CP_STEER_CAL_OK) {
                cal_fail(s, now_ms, evq, r);
                return 0;
            }
            s->cal = cal;
            s->calibrated = true;
            derive(s);
            s->pos = pos_from_adc(s, s->adc_f);
            s->target = 0;
            reset_loop(s, now_ms);
            s->cal_phase = CP_CAL_CENTER;
            s->cal_phase_ms = now_ms;
            duty = 0;
        } else if (timeout) {
            cal_fail(s, now_ms, evq, CP_STEER_CAL_TIMEOUT_POS);
            return 0;
        }
        break;
    case CP_CAL_CENTER:
        duty = control_step(s, now_ms, dt_ms);
        if (s->settled) {
            s->cal_phase = CP_CAL_IDLE;
            s->cal_save_pending = true;
            s->last_cal_result = CP_STEER_CAL_OK;
            duty = 0;
            cp_evq_push(evq, now_ms, CP_EVT_STEER_CALIB_DONE,
                        (int32_t)(((uint32_t)s->cal.adc_lo << 16) | (uint32_t)s->cal.adc_hi));
        } else if (cp_elapsed(now_ms, s->cal_phase_ms) >= s->cfg.cal_center_timeout_ms) {
            cal_fail(s, now_ms, evq, CP_STEER_CAL_CENTER_TIMEOUT);
            return 0;
        }
        break;
    case CP_CAL_IDLE:
    default:
        break;
    }
    return duty;
}

/* ---------------- closed loop ---------------- */

static void enter_settle(cp_steering_t *s)
{
    s->settled = true;
    s->settle_target = s->target;
    s->settle_pos = s->pos;
    s->integ = 0.0f;
}

static int16_t control_step(cp_steering_t *s, uint32_t now_ms, uint32_t dt_ms)
{
    const cp_steering_config_t *c = &s->cfg;
    float err = (float)s->target - s->pos;
    float aerr = cp_absf(err);
    float dt_s = (float)dt_ms / 1000.0f;

    if (s->settled) {
        if (cp_abs_i32((int32_t)s->target - (int32_t)s->settle_target) > (int32_t)c->deadband_permille ||
            cp_absf(s->pos - s->settle_pos) > (float)c->resettle_permille) {
            s->settled = false;
            s->progress_ref = s->pos;
            s->progress_ms = now_ms;
        }
    }
    if (!s->settled) {
        if (aerr <= (float)c->deadband_permille) {
            enter_settle(s);
        } else if (aerr <= (float)c->give_up_band_permille && s->prog_active &&
                   cp_elapsed(now_ms, s->prog_ms) >= c->give_up_ms) {
            enter_settle(s); /* close enough and not getting closer: stop (no hum, no fault) */
        }
    }
    if (s->settled) {
        s->prev_pos = s->pos;
        s->have_prev_pos = true;
        return 0;
    }

    float limit = (float)c->duty_limit_permille;
    float p = c->kp * err;
    float d = 0.0f;
    if (s->have_prev_pos && dt_s > 0.0f) {
        d = -c->kd * (s->pos - s->prev_pos) / dt_s;
    }
    float u_pre = p + s->integ + d;
    if (c->ki > 0.0f && dt_s > 0.0f) {
        bool saturated = cp_absf(u_pre) >= limit;
        if (!saturated || signf_(err) != signf_(u_pre)) {
            s->integ = cp_clamp_f(s->integ + c->ki * err * dt_s, -limit, limit);
        }
    }
    float u = p + s->integ + d;
    if (cp_absf(u) < (float)c->min_duty_permille) {
        float sg = u != 0.0f ? signf_(u) : signf_(err);
        u = sg * (float)c->min_duty_permille;
    }
    u = cp_clamp_f(u, -limit, limit);
    /* Never push further outwards once beyond a soft limit. */
    if ((s->pos > 1000.0f && u > 0.0f) || (s->pos < -1000.0f && u < 0.0f)) {
        u = 0.0f;
    }
    s->prev_pos = s->pos;
    s->have_prev_pos = true;
    return to_motor(s, u);
}

static void filter_sample(cp_steering_t *s, uint16_t raw)
{
    uint16_t med;
    s->adc_raw = raw;
    s->raw_hist[0] = s->raw_hist[1];
    s->raw_hist[1] = s->raw_hist[2];
    s->raw_hist[2] = raw;
    if (s->raw_count < 3u) {
        s->raw_count++;
    }
    if (s->raw_count < 3u) {
        med = raw;
    } else {
        uint16_t a = s->raw_hist[0], b = s->raw_hist[1], c = s->raw_hist[2];
        if ((a <= b && b <= c) || (c <= b && b <= a)) {
            med = b;
        } else if ((b <= a && a <= c) || (c <= a && a <= b)) {
            med = a;
        } else {
            med = c;
        }
    }
    s->last_med = med;
    if (!s->have_sample) {
        s->adc_f = (float)med;
        s->have_sample = true;
    } else {
        s->adc_f += ((float)med - s->adc_f) * (float)s->cfg.filter_alpha_permille / 1000.0f;
    }
}

static void range_check(cp_steering_t *s, uint32_t now_ms)
{
    const cp_steering_config_t *c = &s->cfg;
    float v = s->adc_f;
    bool bad = v < (float)c->adc_rail_low || v > (float)c->adc_rail_high ||
               v < (float)s->cal.adc_lo - (float)c->range_excursion_adc ||
               v > (float)s->cal.adc_hi + (float)c->range_excursion_adc;
    if (!bad) {
        s->range_bad = false;
        return;
    }
    if (!s->range_bad) {
        s->range_bad = true;
        s->range_since_ms = now_ms;
    } else if (cp_elapsed(now_ms, s->range_since_ms) >= c->range_persist_ms) {
        s->faults |= CP_FAULT_STEER_ADC_RANGE;
    }
}

static void block_update(cp_steering_t *s, uint32_t now_ms)
{
    s->blk_new = false;
    s->blk_sum += (float)s->last_med;
    s->blk_n++;
    if (cp_elapsed(now_ms, s->blk_start_ms) >= s->cfg.motion_block_ms) {
        for (int i = 7; i > 0; i--) {
            s->blk_hist[i] = s->blk_hist[i - 1];
        }
        s->blk_hist[0] = s->blk_sum / (float)s->blk_n;
        if (s->blk_valid < 8u) {
            s->blk_valid++;
        }
        s->blk_sum = 0.0f;
        s->blk_n = 0;
        s->blk_start_ms = now_ms;
        s->blk_new = true;
    }
}

static void budget_drain(cp_steering_t *s, uint32_t dt_ms)
{
    s->budget_ms = s->budget_ms > dt_ms ? s->budget_ms - dt_ms : 0u;
}

/* Progress supervision of a non-zero drive. Returns true when the drive must be cut (stall latched). */
static bool supervise_progress(cp_steering_t *s, uint32_t now_ms, uint32_t dt_ms, int16_t drive, cp_evq_t *evq)
{
    const cp_steering_config_t *c = &s->cfg;
    float want = cp_steering_pos_to_adc(s, (float)s->target);
    if (drive == 0) {
        s->prog_active = false;
        budget_drain(s, dt_ms);
        return false;
    }
    if (!s->prog_active || s->prog_target != s->target) {
        s->prog_active = true;
        s->prog_target = s->target;
        s->prog_best = cp_absf(want - s->adc_f);
        s->prog_ms = now_ms;
    } else if (s->blk_new && s->blk_valid > 0u) {
        float e = cp_absf(want - s->blk_hist[0]);
        if (s->prog_best - e >= (float)c->progress_delta_adc) {
            float gained = s->prog_best - e;
            uint32_t credit = (uint32_t)(gained * (float)c->budget_credit_ms_per_100adc / 100.0f);
            s->budget_ms = s->budget_ms > credit ? s->budget_ms - credit : 0u;
            s->prog_best = e;
            s->prog_ms = now_ms;
        }
    }
    s->budget_ms += dt_ms;
    uint32_t limit = cp_abs_i32(drive) >= (int32_t)c->stall_duty_permille ? c->stall_ms : c->stall_low_ms;
    if (cp_elapsed(now_ms, s->prog_ms) >= limit || s->budget_ms >= c->drive_budget_ms) {
        s->faults |= CP_FAULT_STEER_STALL;
        cp_evq_push(evq, now_ms, CP_EVT_STEER_STALL, (int32_t)s->adc_raw);
        return true;
    }
    return false;
}

int16_t cp_steering_update(cp_steering_t *s, uint32_t now_ms, uint16_t adc_raw, bool drive_enable,
                           cp_evq_t *evq)
{
    uint32_t dt = s->have_last ? cp_elapsed(now_ms, s->last_ms) : 0u;
    int16_t drive = 0;
    if (dt > CP_STEER_MAX_DT_MS) {
        dt = CP_STEER_MAX_DT_MS;
    }
    s->have_last = true;
    s->last_ms = now_ms;

    filter_sample(s, adc_raw);
    block_update(s, now_ms);
    if (s->calibrated) {
        s->pos = pos_from_adc(s, s->adc_f);
    }

    if (s->cal_phase != CP_CAL_IDLE) {
        drive = cal_step(s, now_ms, dt, evq);
        if (!drive_enable) {
            drive = 0;
        }
        s->drive = drive;
        return drive;
    }

    if (s->calibrated) {
        range_check(s, now_ms);
    }
    if (!s->calibrated || s->faults != 0u || !drive_enable) {
        reset_loop(s, now_ms);
        budget_drain(s, dt);
        s->drive = 0;
        return 0;
    }

    drive = control_step(s, now_ms, dt);
    if (supervise_progress(s, now_ms, dt, drive, evq)) {
        reset_loop(s, now_ms);
        drive = 0;
    }
    s->drive = drive;
    return drive;
}

/* ---------------- accessors ---------------- */

void cp_steering_set_target(cp_steering_t *s, int16_t permille)
{
    if (!s->calibrated || s->cal_phase != CP_CAL_IDLE) {
        return;
    }
    s->target = (int16_t)cp_clamp_i32(permille, -1000, 1000);
}

void cp_steering_hold(cp_steering_t *s)
{
    if (!s->calibrated || s->cal_phase != CP_CAL_IDLE) {
        return;
    }
    s->target = (int16_t)cp_clamp_i32(cp_round_f(s->pos), -1000, 1000);
}

uint16_t cp_steering_faults(const cp_steering_t *s)
{
    return s->faults;
}

void cp_steering_clear_faults(cp_steering_t *s, uint32_t now_ms)
{
    s->faults = 0;
    s->budget_ms = 0;
    s->range_bad = false;
    reset_loop(s, now_ms);
    cp_steering_hold(s);
}

int16_t cp_steering_target(const cp_steering_t *s)
{
    return s->calibrated ? s->target : 0;
}

int16_t cp_steering_pos(const cp_steering_t *s)
{
    if (!cp_steering_is_calibrated(s)) {
        return CP_STEER_POS_UNKNOWN;
    }
    return (int16_t)cp_clamp_i32(cp_round_f(cp_clamp_f(s->pos, -2000.0f, 2000.0f)), -2000, 2000);
}

uint16_t cp_steering_adc_raw(const cp_steering_t *s)
{
    return s->adc_raw;
}

uint16_t cp_steering_adc_filtered(const cp_steering_t *s)
{
    return (uint16_t)cp_clamp_i32(cp_round_f(s->adc_f), 0, 65535);
}

int16_t cp_steering_drive(const cp_steering_t *s)
{
    return s->drive;
}

bool cp_steering_is_settled(const cp_steering_t *s)
{
    return s->settled;
}
