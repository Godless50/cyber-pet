#include "cp_throttle.h"

#include <stddef.h>

#include "cp_ctl_common.h"

/* Spec 4.2: the ESC needs at least 3 s of neutral after power-up. Shorter configs are raised. */
#define CP_THROTTLE_MIN_ARMING_MS 3000u
/* A gap between updates longer than this is treated as this long (bounds one ramp step). */
#define CP_THROTTLE_MAX_DT_MS 50u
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
    cfg->dt_brake_permille = 300;
    cfg->dt_brake_ms = 150;
    cfg->dt_neutral_ms = 150;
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
    if (c->arming_ms < CP_THROTTLE_MIN_ARMING_MS) {
        c->arming_ms = CP_THROTTLE_MIN_ARMING_MS;
    }
    if (c->reverse_mode != CP_REVERSE_DIRECT && c->reverse_mode != CP_REVERSE_DOUBLE_TAP &&
        c->reverse_mode != CP_REVERSE_DISABLED) {
        c->reverse_mode = CP_REVERSE_DISABLED;
    }
    if (c->dt_brake_permille > 1000u) {
        c->dt_brake_permille = 1000u;
    }
}

static void set_neutral_now(cp_throttle_t *t, uint32_t now_ms)
{
    if (t->applied_u != 0 || t->phase == CP_TH_PHASE_DT_BRAKE) {
        t->neutral_since_ms = now_ms;
    }
    t->applied_u = 0;
    t->phase = CP_TH_PHASE_RUN;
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
}

void cp_throttle_disarm(cp_throttle_t *t, uint32_t now_ms)
{
    set_neutral_now(t, now_ms);
    t->target_permille = 0;
    t->armed = false;
    t->arming_active = false;
    /* A freshly powered ESC starts in forward mode. */
    t->reverse_engaged = false;
    t->pulse_us = t->cfg.neutral_us;
}

void cp_throttle_start_arming(cp_throttle_t *t, uint32_t now_ms)
{
    set_neutral_now(t, now_ms);
    t->target_permille = 0;
    t->armed = false;
    t->arming_active = true;
    t->arm_start_ms = now_ms;
    t->reverse_engaged = false;
    t->pulse_us = t->cfg.neutral_us;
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
    t->pulse_us = t->cfg.neutral_us;
}

uint16_t cp_throttle_set_limit(cp_throttle_t *t, uint16_t permille)
{
    uint16_t nl = permille > t->cfg.limit_ceiling_permille ? t->cfg.limit_ceiling_permille : permille;
    uint16_t ol = t->limit_permille;
    if (nl == 0u) {
        t->applied_u = 0;
    } else if (ol != nl && t->applied_u != 0) {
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

/* Moves *cur towards goal by at most step (both in fixed point units). */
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
    uint32_t rate = growing ? t->cfg.accel_permille_per_s : t->cfg.decel_permille_per_s;
    /* rate [permille/s] * dt [ms] = permille/1000 = fixed point units. */
    int32_t step = (int32_t)(rate * dt_ms);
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
        t->applied_u = -(int32_t)t->cfg.dt_brake_permille * CP_U_PER_PERMILLE;
        return;
    }
    if (t->last_dir != 0 && des_sign != t->last_dir &&
        cp_elapsed(now_ms, t->neutral_since_ms) < t->cfg.dir_change_neutral_ms) {
        return; /* gearbox protection: stay at neutral a bit longer */
    }
    t->applied_u = ramp_step(t, 0, goal, dt_ms);
}

uint16_t cp_throttle_update(cp_throttle_t *t, uint32_t now_ms, bool inhibit)
{
    uint32_t dt = t->have_last ? cp_elapsed(now_ms, t->last_ms) : 0u;
    if (dt > CP_THROTTLE_MAX_DT_MS) {
        dt = CP_THROTTLE_MAX_DT_MS;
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
        t->pulse_us = t->cfg.neutral_us;
        return t->pulse_us;
    }
    if (inhibit) {
        t->target_permille = 0;
        set_neutral_now(t, now_ms);
        t->pulse_us = t->cfg.neutral_us;
        return t->pulse_us;
    }

    int32_t before = t->applied_u;
    switch (t->phase) {
    case CP_TH_PHASE_DT_BRAKE:
        if (t->target_permille >= 0) {
            set_neutral_now(t, now_ms); /* reverse no longer wanted */
        } else if (cp_elapsed(now_ms, t->phase_start_ms) >= t->cfg.dt_brake_ms) {
            t->applied_u = 0;
            t->neutral_since_ms = now_ms;
            t->phase = CP_TH_PHASE_DT_NEUTRAL;
            t->phase_start_ms = now_ms;
        } else {
            t->applied_u = -(int32_t)t->cfg.dt_brake_permille * CP_U_PER_PERMILLE;
        }
        before = 0; /* the brake pulse never updates last_dir */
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
        break;
    }

    if (t->phase == CP_TH_PHASE_RUN) {
        if (t->applied_u != 0) {
            t->last_dir = (int8_t)cp_sign_i32(t->applied_u);
            if (t->applied_u > 0) {
                t->reverse_engaged = false;
            }
        } else if (before != 0) {
            t->neutral_since_ms = now_ms;
        }
    }

    /* ---- permille -> microseconds, then the unconditional hard clamp ---- */
    int32_t lim_span = (int32_t)((uint32_t)t->cfg.span_us * t->limit_permille / 1000u);
    int32_t ceil_span = (int32_t)cp_throttle_ceiling_span_us(t);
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
    off = cp_clamp_i32(off, -lim_span, lim_span);
    off = cp_clamp_i32(off, -ceil_span, ceil_span);
    int32_t pulse = (int32_t)t->cfg.neutral_us + off;
    pulse = cp_clamp_i32(pulse, t->cfg.pulse_min_us, t->cfg.pulse_max_us);
    pulse = cp_clamp_i32(pulse, (int32_t)CP_ESC_PULSE_ABS_MIN_US, (int32_t)CP_ESC_PULSE_ABS_MAX_US);
    t->pulse_us = (uint16_t)pulse;
    return t->pulse_us;
}

int16_t cp_throttle_target(const cp_throttle_t *t)
{
    return t->target_permille;
}

int16_t cp_throttle_applied(const cp_throttle_t *t)
{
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
