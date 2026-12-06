#include "cp_config.h"

#include "sdkconfig.h"

#if CONFIG_CP_THROTTLE_LIMIT_DEFAULT_PERMILLE > CONFIG_CP_THROTTLE_LIMIT_CEILING_PERMILLE
#warning "CP_THROTTLE_LIMIT_DEFAULT_PERMILLE is above the ceiling and will be clamped to it"
#endif

void cp_config_build(cp_sup_config_t *cfg)
{
    cp_sup_config_default(cfg);

    cp_throttle_config_t *t = &cfg->throttle;
    t->neutral_us = 1500; /* docs/protocol.md section 3: neutral is exactly 1500 us */
    t->span_us = CONFIG_CP_ESC_SPAN_US;
    t->limit_ceiling_permille = CONFIG_CP_THROTTLE_LIMIT_CEILING_PERMILLE;
    t->limit_default_permille = CONFIG_CP_THROTTLE_LIMIT_DEFAULT_PERMILLE;
    t->deadband_us = CONFIG_CP_ESC_DEADBAND_US;
    t->accel_permille_per_s = CONFIG_CP_THROTTLE_ACCEL_PERMILLE_PER_S;
    t->decel_permille_per_s = CONFIG_CP_THROTTLE_DECEL_PERMILLE_PER_S;
    t->arming_ms = CONFIG_CP_ESC_ARMING_MS;
    t->dir_change_neutral_ms = CONFIG_CP_REVERSE_DIR_CHANGE_NEUTRAL_MS;
    t->max_ramp_down_ms = CONFIG_CP_THROTTLE_MAX_RAMP_DOWN_MS;
#if CONFIG_CP_REVERSE_DOUBLE_TAP
    t->reverse_mode = CP_REVERSE_DOUBLE_TAP;
    t->dt_brake_us = CONFIG_CP_REVERSE_DT_BRAKE_US;
    t->dt_brake_ms = CONFIG_CP_REVERSE_DT_BRAKE_MS;
    t->dt_neutral_ms = CONFIG_CP_REVERSE_DT_NEUTRAL_MS;
#elif CONFIG_CP_REVERSE_DISABLED
    t->reverse_mode = CP_REVERSE_DISABLED;
#else
    t->reverse_mode = CP_REVERSE_DIRECT;
#endif

    cp_steering_config_t *s = &cfg->steering;
#if CONFIG_CP_STEER_RIGHT_IS_ADC_HIGH
    s->right_is_adc_high = true;
#else
    s->right_is_adc_high = false;
#endif
    s->duty_limit_permille = CONFIG_CP_STEER_DUTY_LIMIT_PERMILLE;
    s->min_duty_permille = CONFIG_CP_STEER_MIN_DUTY_PERMILLE;
    s->kp = (float)CONFIG_CP_STEER_KP_X1000 / 1000.0f;
    s->ki = (float)CONFIG_CP_STEER_KI_X1000 / 1000.0f;
    s->kd = (float)CONFIG_CP_STEER_KD_X1000 / 1000.0f;
    s->deadband_permille = CONFIG_CP_STEER_DEADBAND_PERMILLE;
    s->resettle_permille = (uint16_t)(2 * CONFIG_CP_STEER_DEADBAND_PERMILLE);
    s->give_up_band_permille = (uint16_t)(CONFIG_CP_STEER_DEADBAND_PERMILLE * 8 / 3);
    s->soft_margin_permille = CONFIG_CP_STEER_SOFT_MARGIN_PERMILLE;
    s->cal_duty_permille = CONFIG_CP_STEER_CAL_DUTY_PERMILLE;
    s->cal_timeout_ms = CONFIG_CP_STEER_CAL_TIMEOUT_MS;
    s->stall_duty_permille = CONFIG_CP_STEER_STALL_DUTY_PERMILLE;
    s->stall_ms = CONFIG_CP_STEER_STALL_MS;
    s->stall_low_ms = CONFIG_CP_STEER_STALL_LOW_MS;
    s->drive_budget_ms = CONFIG_CP_STEER_DRIVE_BUDGET_MS;

    cp_batt_config_t *d = &cfg->drive_batt;
    d->r_top_ohm = CONFIG_CP_VBAT_DRIVE_R_TOP_OHM;
    d->r_bottom_ohm = CONFIG_CP_VBAT_DRIVE_R_BOTTOM_OHM;
    d->gain_permille = CONFIG_CP_VBAT_DRIVE_GAIN_PERMILLE;
    d->offset_mv = CONFIG_CP_VBAT_DRIVE_OFFSET_MV;
    d->warn_mv = CONFIG_CP_VBAT_DRIVE_WARN_MV;
    d->cutoff_mv = CONFIG_CP_VBAT_DRIVE_CUTOFF_MV;
    d->recover_mv = CONFIG_CP_VBAT_DRIVE_RECOVER_MV;
    d->load_cutoff_mv = CONFIG_CP_VBAT_DRIVE_LOAD_CUTOFF_MV;
    d->persist_ms = CONFIG_CP_VBAT_PERSIST_MS;
    d->absent_mv = CONFIG_CP_VBAT_DRIVE_ABSENT_MV;
    d->absent_persist_ms = CONFIG_CP_VBAT_DRIVE_ABSENT_PERSIST_MS;
    d->quiet_throttle_permille = CONFIG_CP_VBAT_QUIET_THROTTLE_PERMILLE;
    d->settle_ms = CONFIG_CP_VBAT_SETTLE_MS;
#if CONFIG_CP_VBAT_DRIVE_ABSENT_IGNORE
    d->absent_policy = CP_BATT_ABSENT_IGNORE;
#else
    d->absent_policy = CP_BATT_ABSENT_CUTOFF;
#endif

    cp_batt_config_t *l = &cfg->logic_batt;
    l->r_top_ohm = CONFIG_CP_VBAT_LOGIC_R_TOP_OHM;
    l->r_bottom_ohm = CONFIG_CP_VBAT_LOGIC_R_BOTTOM_OHM;
    l->gain_permille = CONFIG_CP_VBAT_LOGIC_GAIN_PERMILLE;
    l->offset_mv = CONFIG_CP_VBAT_LOGIC_OFFSET_MV;
    l->warn_mv = CONFIG_CP_VBAT_LOGIC_WARN_MV;
    l->cutoff_mv = CONFIG_CP_VBAT_LOGIC_CUTOFF_MV;
    l->recover_mv = CONFIG_CP_VBAT_LOGIC_RECOVER_MV;
    l->persist_ms = CONFIG_CP_VBAT_PERSIST_MS;
    l->absent_mv = CONFIG_CP_VBAT_ABSENT_MV;
#if CONFIG_CP_VBAT_LOGIC_ABSENT_CUTOFF
    l->absent_policy = CP_BATT_ABSENT_CUTOFF;
#else
    l->absent_policy = CP_BATT_ABSENT_IGNORE;
#endif

    cfg->telemetry_period_ms = CONFIG_CP_TELEMETRY_PERIOD_MS;
}
