#include "cp_throttle.h"

#include <stddef.h>

#include "cp_ctl_common.h"

/* Spec 4.2: the ESC needs at least 3 s of neutral after power-up. Shorter configs are raised. */
#define CP_THROTTLE_MIN_ARMING_MS 3000u
/* An accel step is computed from at most this much elapsed time (bounds one upward step after a
 * stall). Decel steps use the real elapsed time (a late update may only bring the output closer to
 * neutral). */
#define CP_THROTTLE_MAX_ACCEL_DT_MS 50u
#define CP_THROTTLE_MAX_DECEL_DT_MS 60000u
#define CP_U_PER_PERMILLE 1000

void cp_throttle_config_default(cp_throttle_config_t *cfg)
{
    cfg->neutral_us = 1500;
    cfg->span_us = 500;
    cfg->pulse_min_us = CP_ESC_PULSE_ABS_MIN_US;
    cfg->pulse_max_us = CP_ESC_PULSE_ABS_MAX_US;
    cfg->limit_ceiling_permille = 300;
    cfg->limit_default_permille = 200;
    cfg->deadband_us = 0;
    cfg->accel_permille_per_s = 1000;
    cfg->decel_permille_per_s = 4000;
    cfg->arming_ms = 3000;
    cfg->reverse_mode = CP_REVERSE_DIRECT;
    cfg->dir_change_neutral_ms = 250;
    cfg->dt_brake_permille = 0;
    cfg->dt_brake_ms = 150;
    cfg->dt_neutral_ms = 150;
    cfg->dt_brake_us = 150;
    cfg->max_ramp_down_ms = 250;
}

static void sanitise(cp_throttle_config_t *c)
{
    if (c->pulse_min_us < CP_ESC_PULSE_ABS_MIN_US || c->pulse_min_us > CP_ESC_PULSE_ABS_MAX_US) {
        c->pulse_min_us = CP_ESC_PULSE_ABS_MIN_US;
    }
    if (c->pulse_max_us > CP_ESC_PULSE_ABS_MAX_US || c->pulse_max_us < CP_ESC_PULSE_ABS_MIN_US) {
        c->pulse_max_us = CP_ESC_PULSE_ABS_MAX_US;
    }
    if (c->pulse_min_us > c->pulse_max_us) {
        c->pulse_min_us = CP_ESC_PULSE_ABS_MIN_US;
        c->pulse_max_us = CP_ESC_PULSE_ABS_MAX_US;
    }
    if (c->neutral_us < c->pulse_min_us || c->neutral_us > c->pulse_max_us) {
        c->neutral_us = (uint16_t)((c->pulse_min_us + c->pulse_max_us) / 2u);
    }
    if (c->span_us > 1000u) {
        c->span_us = 1000u;
    }
    if (c->limit_ceiling_permille > 1000u) {
        c->limit_ceiling_permille = 1000u;
    }
    if (c->limit_default_permille > c->limit_ceiling_permille) {
        c->limit_default_permille = c->limit_ceiling_permille;
    }
    if (c->accel_permille_per_s == 0u) {
        c->accel_permille_per_s = 1u;
    }
    if (c->decel_permille_per_s == 0u) {
        c->decel_permille_per_s = 1u;
    }
    if (c->max_ramp_down_ms == 0u) {
        /* derive the bound from the decel rate (rounded up) */
        uint32_t ms = (1000000u + c->decel_permille_per_s - 1u) / c->decel_permille_per_s;
        c->max_ramp_down_ms = (uint16_t)(ms > 65535u ? 65535u : ms);
    } else {
        /* raise the decel rate so that 1000 permille always reaches 0 within max_ramp_down_ms */
        uint32_t need = (1000000u + c->max_ramp_down_ms - 1u) / c->max_ramp_down_ms;
        if (need > 65535u) {
            need = 65535u;
        }
        if (c->decel_permille_per_s < need) {
            c->decel_permille_per_s = (uint16_t)need;
        }
    }
    if (c->arming_ms < CP_THROTTLE_MIN_ARMING_MS) {
        c->arming_ms = CP_THROTTLE_MIN_ARMING_MS;
    }
    if (c->reverse_mode != CP_REVERSE_DIRECT && c->reverse_mode != CP_REVERSE_DOUBLE_TAP &&
        c->reverse_mode != CP_REVERSE_DISABLED) {
        c->reverse_mode = CP_REVERSE_DISABLED;
    }
    {
        uint32_t ceil_span = (uint32_t)c->span_us * c->limit_ceiling_permille / 1000u;
        if (c->dt_brake_us > ceil_span) {
            c->dt_brake_us = (uint16_t)ceil_span;
        }
    }
}

/* Records an emitted pulse offset for the pulse-level dwell bookkeeping. */
static void track_pulse(cp_throttle_t *t, uint32_t now_ms, int32_t off, bool brake)
{
    if (off == 0) {
        if (t->pulse_nonneutral) {
            t->neutral_since_ms = now_ms;
        }
        t->pulse_nonneutral = false;
        return;
    }
    t->pulse_nonneutral = true;
    if (!brake) {
        t->last_dir = (int8_t)cp_sign_i32(off);
        if (off > 0) {
            t->reverse_engaged = false; /* a forward pulse puts a fwd/brake/rev ESC back in forward mode */
        }
    }
}

/* Neutral from now on (no ramp). The dwell bookkeeping is done when the pulse is actually emitted
 * (cp_throttle_update), so "neutral since" always refers to an emitted neutral pulse. */
static void set_neutral_now(cp_throttle_t *t, uint32_t now_ms)
{
    (void)now_ms;
    t->applied_u = 0;
    t->phase = CP_TH_PHASE_RUN;
    t->pulse_us = t->cfg.neutral_us;
}

void cp_throttle_init(cp_throttle_t *t, const cp_throttle_config_t *cfg, uint32_t now_ms)
{
    t->cfg = *cfg;
    sanitise(&t->cfg);
    t->limit_permille = t->cfg.limit_default_permille;
    t->armed = false;
    t->arming_active = true;
    t->arm_start_ms = now_ms;
    t->target_permille = 0;
    t->applied_u = 0;
    t->last_dir = 0;
    t->reverse_engaged = false;
    t->neutral_since_ms = now_ms;
    t->phase = CP_TH_PHASE_RUN;
    t->phase_start_ms = now_ms;
    t->have_last = false;
    t->last_ms = now_ms;
    t->pulse_us = t->cfg.neutral_us;
    t->pulse_nonneutral = false;
}

void cp_throttle_disarm(cp_throttle_t *t, uint32_t now_ms)
{
    set_neutral_now(t, now_ms);
    t->target_permille = 0;
    t->armed = false;
    t->arming_active = false;
    /* A freshly powered ESC starts in forward mode. */
    t->reverse_engaged = false;
}

void cp_throttle_start_arming(cp_throttle_t *t, uint32_t now_ms)
{
    set_neutral_now(t, now_ms);
    t->target_permille = 0;
    t->armed = false;
    t->arming_active = true;
    t->arm_start_ms = now_ms;
    t->reverse_engaged = false;
}

bool cp_throttle_is_armed(const cp_throttle_t *t)
{
    return t->armed;
}

bool cp_throttle_is_arming(const cp_throttle_t *t)
{
    return !t->armed && t->arming_active;
}

void cp_throttle_set_target(cp_throttle_t *t, int16_t permille)
{
    int32_t v = cp_clamp_i32(permille, -1000, 1000);
    if (!t->armed) {
        v = 0;
    }
    if (v < 0 && t->cfg.reverse_mode == CP_REVERSE_DISABLED) {
        v = 0;
    }
    t->target_permille = (int16_t)v;
}

void cp_throttle_stop(cp_throttle_t *t, uint32_t now_ms)
{
    t->target_permille = 0;
    set_neutral_now(t, now_ms);
}

uint16_t cp_throttle_set_limit(cp_throttle_t *t, uint16_t permille)
{
    uint16_t nl = permille > t->cfg.limit_ceiling_permille ? t->cfg.limit_ceiling_permille : permille;
    uint16_t ol = t->limit_permille;
    if (nl == 0u) {
        /* The next update emits neutral (and records when); the ramp restarts from 0 afterwards. */
        t->applied_u = 0;
        if (t->phase != CP_TH_PHASE_RUN) {
            t->phase = CP_TH_PHASE_RUN;
        }
    } else if (ol != nl && ol != 0u && t->applied_u != 0) {
        /* Keep the physical output (applied * limit) constant; the ramp then moves it. */
        int64_t scaled = (int64_t)t->applied_u * (int64_t)ol / (int64_t)nl;
        if (scaled > 1000 * CP_U_PER_PERMILLE) {
            scaled = 1000 * CP_U_PER_PERMILLE;
        } else if (scaled < -1000 * CP_U_PER_PERMILLE) {
            scaled = -1000 * CP_U_PER_PERMILLE;
        }
        t->applied_u = (int32_t)scaled;
    }
    t->limit_permille = nl;
    return nl;
}

uint16_t cp_throttle_get_limit(const cp_throttle_t *t)
{
    return t->limit_permille;
}

uint16_t cp_throttle_get_ceiling(const cp_throttle_t *t)
{
    return t->cfg.limit_ceiling_permille;
}

uint16_t cp_throttle_ceiling_span_us(const cp_throttle_t *t)
{
    return (uint16_t)((uint32_t)t->cfg.span_us * t->cfg.limit_ceiling_permille / 1000u);
}

uint16_t cp_throttle_max_ramp_down_ms(const cp_throttle_t *t)
{
    return t->cfg.max_ramp_down_ms;
}

uint16_t cp_throttle_brake_us(const cp_throttle_t *t)
{
    return t->cfg.dt_brake_us;
}

/* Moves cur towards goal by at most step (both in fixed point units). */
static int32_t approach(int32_t cur, int32_t goal, int32_t step)
{
    if (cur < goal) {
        return (goal - cur) > step ? cur + step : goal;
    }
    return (cur - goal) > step ? cur - step : goal;
}

static int32_t ramp_step(const cp_throttle_t *t, int32_t cur, int32_t goal, uint32_t dt_ms)
{
    /* Same sign (or from zero) and growing in magnitude -> accel, otherwise decel. */
    bool growing = cp_abs_i32(goal) > cp_abs_i32(cur) && (cur == 0 || cp_sign_i32(cur) == cp_sign_i32(goal));
    uint32_t dt = dt_ms;
    uint32_t rate;
    if (growing) {
        rate = t->cfg.accel_permille_per_s;
        if (dt > CP_THROTTLE_MAX_ACCEL_DT_MS) {
            dt = CP_THROTTLE_MAX_ACCEL_DT_MS;
        }
    } else {
        rate = t->cfg.decel_permille_per_s;
    }
    /* rate [permille/s] * dt [ms] = permille/1000 = fixed point units; saturate. */
    uint64_t step64 = (uint64_t)rate * dt;
    int32_t step = step64 > 2000000u ? 2000000 : (int32_t)step64;
    if (!growing && cur != 0 && cp_sign_i32(goal) != cp_sign_i32(cur)) {
        /* Opposite or zero goal: stop exactly at zero, never cross it in one step. */
        goal = 0;
    }
    return approach(cur, goal, step);
}

static void run_phase(cp_throttle_t *t, uint32_t now_ms, uint32_t dt_ms)
{
    int32_t goal = (int32_t)t->target_permille * CP_U_PER_PERMILLE;
    int32_t cur = t->applied_u;
    int32_t des_sign = cp_sign_i32(goal);

    if (cur != 0) {
        t->applied_u = ramp_step(t, cur, goal, dt_ms);
        return;
    }
    if (des_sign == 0) {
        return;
    }
    if (des_sign < 0 && t->cfg.reverse_mode == CP_REVERSE_DOUBLE_TAP && !t->reverse_engaged) {
        /* ESC is in forward mode: first reverse pulse brakes, then neutral, then reverse. */
        t->phase = CP_TH_PHASE_DT_BRAKE;
        t->phase_start_ms = now_ms;
        return;
    }
    if (t->last_dir != 0 && des_sign != t->last_dir && !t->pulse_nonneutral &&
        cp_elapsed(now_ms, t->neutral_since_ms) < t->cfg.dir_change_neutral_ms) {
        return; /* gearbox protection: stay at neutral a bit longer */
    }
    if (t->last_dir != 0 && des_sign != t->last_dir && t->pulse_nonneutral) {
        return; /* still emitting the previous direction (e.g. sub-us residue): wait for neutral */
    }
    t->applied_u = ramp_step(t, 0, goal, dt_ms);
}

/* permille -> us offset from neutral, without any clamp. */
static int32_t applied_to_offset(const cp_throttle_t *t, int32_t lim_span)
{
    int32_t mag_u = cp_abs_i32(t->applied_u);
    int32_t off = 0;
    if (mag_u >= CP_U_PER_PERMILLE && lim_span > 0) {
        int32_t db = (int32_t)t->cfg.deadband_us;
        if (db >= lim_span) {
            off = lim_span;
        } else {
            off = db + (int32_t)((int64_t)mag_u * (lim_span - db) / (1000 * CP_U_PER_PERMILLE));
        }
        off *= cp_sign_i32(t->applied_u);
    }
    return off;
}

static uint16_t emit(cp_throttle_t *t, uint32_t now_ms, int32_t off, bool brake)
{
    int32_t ceil_span = (int32_t)cp_throttle_ceiling_span_us(t);
    int32_t lim_span = (int32_t)((uint32_t)t->cfg.span_us * t->limit_permille / 1000u);
    if (brake) {
        off = -cp_clamp_i32((int32_t)t->cfg.dt_brake_us, 0, ceil_span);
    } else {
        /* Pulse-level dwell guard (cannot be bypassed by any internal path). */
        int32_t sg = cp_sign_i32(off);
        if (sg != 0 && t->last_dir != 0 && sg != t->last_dir &&
            (t->pulse_nonneutral || cp_elapsed(now_ms, t->neutral_since_ms) < t->cfg.dir_change_neutral_ms)) {
            off = 0;
            t->applied_u = 0;
        }
        off = cp_clamp_i32(off, -lim_span, lim_span);
    }
    off = cp_clamp_i32(off, -ceil_span, ceil_span);
    int32_t pulse = (int32_t)t->cfg.neutral_us + off;
    pulse = cp_clamp_i32(pulse, t->cfg.pulse_min_us, t->cfg.pulse_max_us);
    pulse = cp_clamp_i32(pulse, (int32_t)CP_ESC_PULSE_ABS_MIN_US, (int32_t)CP_ESC_PULSE_ABS_MAX_US);
    t->pulse_us = (uint16_t)pulse;
    track_pulse(t, now_ms, pulse - (int32_t)t->cfg.neutral_us, brake);
    return t->pulse_us;
}

uint16_t cp_throttle_update(cp_throttle_t *t, uint32_t now_ms, bool inhibit)
{
    uint32_t dt = t->have_last ? cp_elapsed(now_ms, t->last_ms) : 0u;
    if (dt > CP_THROTTLE_MAX_DECEL_DT_MS) {
        dt = CP_THROTTLE_MAX_DECEL_DT_MS;
    }
    t->have_last = true;
    t->last_ms = now_ms;

    if (!t->armed) {
        if (t->arming_active && cp_elapsed(now_ms, t->arm_start_ms) >= t->cfg.arming_ms) {
            t->armed = true;
            t->arming_active = false;
        }
        t->target_permille = 0;
        set_neutral_now(t, now_ms);
        return emit(t, now_ms, 0, false);
    }
    if (inhibit) {
        t->target_permille = 0;
        set_neutral_now(t, now_ms);
        return emit(t, now_ms, 0, false);
    }
    if (t->limit_permille == 0u) {
        /* Limit 0 behaves like a hold at neutral: the target is kept, nothing else evolves. */
        set_neutral_now(t, now_ms);
        return emit(t, now_ms, 0, false);
    }

    bool brake = false;
    switch (t->phase) {
    case CP_TH_PHASE_DT_BRAKE:
        if (t->target_permille >= 0) {
            t->applied_u = 0; /* reverse no longer wanted */
            t->phase = CP_TH_PHASE_RUN;
        } else if (cp_elapsed(now_ms, t->phase_start_ms) >= t->cfg.dt_brake_ms) {
            t->applied_u = 0;
            t->phase = CP_TH_PHASE_DT_NEUTRAL;
            t->phase_start_ms = now_ms;
        } else {
            brake = true;
        }
        break;
    case CP_TH_PHASE_DT_NEUTRAL:
        t->applied_u = 0;
        if (t->target_permille >= 0) {
            t->phase = CP_TH_PHASE_RUN;
        } else if (cp_elapsed(now_ms, t->phase_start_ms) >= t->cfg.dt_neutral_ms) {
            t->reverse_engaged = true;
            t->phase = CP_TH_PHASE_RUN;
            run_phase(t, now_ms, dt);
        }
        break;
    case CP_TH_PHASE_RUN:
    default:
        t->phase = CP_TH_PHASE_RUN;
        run_phase(t, now_ms, dt);
        brake = t->phase == CP_TH_PHASE_DT_BRAKE; /* sequence started this update */
        break;
    }

    int32_t lim_span = (int32_t)((uint32_t)t->cfg.span_us * t->limit_permille / 1000u);
    return emit(t, now_ms, brake ? 0 : applied_to_offset(t, lim_span), brake);
}

int16_t cp_throttle_target(const cp_throttle_t *t)
{
    return t->target_permille;
}

int16_t cp_throttle_applied(const cp_throttle_t *t)
{
    if (t->phase == CP_TH_PHASE_DT_BRAKE) {
        /* report the brake pulse as a negative applied value (fraction of the ceiling span) */
        uint16_t cs = cp_throttle_ceiling_span_us(t);
        uint32_t lim_span = (uint32_t)t->cfg.span_us * t->limit_permille / 1000u;
        if (lim_span == 0u || cs == 0u) {
            return 0;
        }
        int32_t v = (int32_t)((uint32_t)t->cfg.dt_brake_us * 1000u / lim_span);
        return (int16_t)-cp_clamp_i32(v, 0, 1000);
    }
    return (int16_t)(t->applied_u / CP_U_PER_PERMILLE);
}

bool cp_throttle_is_neutral(const cp_throttle_t *t)
{
    return t->applied_u == 0 && t->phase != CP_TH_PHASE_DT_BRAKE;
}

uint16_t cp_throttle_pulse(const cp_throttle_t *t)
{
    return t->pulse_us;
}
